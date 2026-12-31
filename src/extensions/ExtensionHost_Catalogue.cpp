#include "extensions/ExtensionHostInternal.h"

#include <cassert>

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

template <typename Map, typename Key>
auto mapValue(const Map &map, const Key &key) -> typename Map::mapped_type
{
    if (const auto it = map.find(key); it != map.end()) return it->second;
    return {};
}

template <typename Map, typename Key>
auto mapTake(Map &map, const Key &key) -> typename Map::mapped_type
{
    if (const auto it = map.find(key); it != map.end()) {
        auto val = std::move(it->second);
        map.erase(it);
        return val;
    }
    return {};
}

template <typename Map>
auto mapKeys(const Map &map) -> std::vector<typename Map::key_type>
{
    std::vector<typename Map::key_type> out;
    out.reserve(map.size());
    for (const auto &[k, _] : map) out.push_back(k);
    return out;
}

bool validCollectionKind(const Json *value)
{
    if (!value) return true;
    if (!value->is_string()) return false;
    const auto &s = value->get_ref<const std::string &>();
    return s == "finite" || s == "generated" || s == "unknown";
}

// A null token ends the collection, as in every other paged reply.
bool validQueueCursor(const Json *value)
{
    if (!value || value->is_null()) return true;
    if (!value->is_string()) return false;
    const auto &token = value->get_ref<const std::string &>();
    return !token.empty() && token.size() <= ExtensionCatalogue::Wire::cursorBytes;
}

void appendCollectionKind(Json &out, const Json &response)
{
    if (muzaiten::native::getBool(response, "is_dynamic", false)) out["collection_kind"] = "generated";
    else if (const Json *kind = muzaiten::native::findField(response, "collection_kind")) out["collection_kind"] = *kind;
}
} // namespace

std::optional<ExtensionReadiness> ExtensionHost::Impl::explicitCapabilityReadiness(const Entry &entry, const std::string &capability)
{
    const ExtensionReadiness *effective = nullptr;
    for (const auto &ready : entry.manifest.status.readiness) {
        if (ready.capability != capability) continue;
        if (ready.connection == entry.binding) return ready;
        if (!ready.connection) effective = &ready;
    }
    return effective ? std::optional{*effective} : std::nullopt;
}

std::string ExtensionHost::Impl::serviceReadiness(const Entry &entry, const std::string &capability)
{
    const ExtensionReadiness *effective = nullptr;
    for (const auto &ready : entry.manifest.status.readiness) {
        if (ready.capability != capability) continue;
        if (ready.connection == entry.binding) { effective = &ready; break; }
        if (!ready.connection) effective = &ready;
    }
    if (!effective) return std::string("unavailable");
    using enum ExtensionReadiness::State;
    switch (effective->state) {
    case Ready: return {};
    case NeedsSignIn: return std::string("needs_sign_in");
    case Degraded: return effective->reason.empty() ? std::string("degraded") : effective->reason;
    case Unavailable: return effective->reason == std::string("storage_unavailable") ? effective->reason : std::string("unavailable");
    }
    return {};
}

std::string ExtensionHost::Impl::serviceAdmission(const Entry *entry, const ExtensionConnectionRef &connection, const std::string &capability)
{
    if (!entry || !entry->enabled || !containsStr(entry->manifest.status.granted, capability))
        return std::string("capability_denied");
    const auto approved = readApproval(settings.setting(approvalKey(entry->manifest.status.id)));
    if (!containsStr(grantFor(entry->manifest, approved), capability))
        return std::string("capability_denied");
    if (!backlogsLoaded || !eligible(*entry) || !live(*entry, entry->generation))
        return std::string("extension_unavailable");
    const auto *row = currentConnection(*entry);
    if (!row || !entry->binding) {
        const auto readiness = serviceReadiness(*entry, capability);
        return readiness.empty() ? std::string("stale_connection") : readiness;
    }
    if (entry->opening || entry->removing || entry->binding != connection
        || row->status.ref != connection || row->fingerprint != approved.fingerprint)
        return std::string("stale_connection");
    return serviceReadiness(*entry, capability);
}

Async::Result<ExtensionCatalogue::Result> ExtensionHost::Impl::catalogueFailure(Async::RequestId id, std::string code)
{
    const bool stale = code == std::string("stale_navigation") || code == std::string("stale_connection") || code == std::string("stale_cursor");
    const auto status = stale ? Async::Status::Superseded
        : code == std::string("canceled") ? Async::Status::Canceled : Async::Status::Failed;
    const auto message = code == std::string("catalogue_limit") ? std::string("Catalogue page exceeds the browsing limit.")
        : code == std::string("stale_cursor") ? std::string("Catalogue continuation expired. Refresh the collection.")
        : std::string("Catalogue request did not complete");
    return {id, 0, status, {}, {code, message}};
}

void ExtensionHost::Impl::postCatalogueFailure(muzaiten::native::AliveToken owner, Async::RequestId id, std::string code, ExtensionCatalogue::Reply done)
{
    if (owner.alive() && done) post([owner = std::move(owner), failure = catalogueFailure(id, std::move(code)), done = std::move(done)]() mutable {
        if (owner.alive()) done(std::move(failure));
    });
}

void ExtensionHost::Impl::abandonCatalogue(const CatalogueOwner *owner, const std::string &code, bool cancelWire)
{
    auto it = catalogue.find(owner);
    if (it == catalogue.end()) return;
    auto navigation = std::move(it->second);
    catalogue.erase(it);
    clearCatalogueOwnerHook(navigation.owner);
    abandonNavigationArtwork(owner, code == std::string("invalid_catalogue_reply") ? std::string("invalid_resource_reply") : code, cancelWire);
    if (!navigation.pending) return;
    auto &pending = *navigation.pending;
    const auto *entry = find(navigation.session.extension);
    if (cancelWire && entry && entry->generation == navigation.session.processGeneration && entry->process)
        entry->process->cancel(pending.id);
    postCatalogueFailure(navigation.ownerAlive, pending.id, code, std::move(pending.done));
}

void ExtensionHost::Impl::clearReadinessInvalidatedRoutes(const std::string &extensionId)
{
    for (auto it = readinessInvalidatedRoutes.begin(); it != readinessInvalidatedRoutes.end();) {
        if (it->second.session.extension == extensionId) it = readinessInvalidatedRoutes.erase(it);
        else ++it;
    }
}

bool ExtensionHost::Impl::sameCatalogueActionContext(const std::string &routeId, const ExtensionCatalogue::Session &session,
                                std::uint64_t serial, bool detail) const
{
    if (!serial) return false;
    const auto entryIt = entries.find(session.extension);
    if (entryIt == entries.end()) return false;
    const Entry &entry = entryIt->second;
    if (!entry.enabled || entry.opening || entry.removing
        || entry.generation != session.processGeneration
        || entry.approval.fingerprint != session.fingerprint
        || entry.binding != session.connection) {
        return false;
    }
    if (const auto route = mapValue(catalogueRoutes, routeId)) {
        return route->session && *route->session == session
            && detail == (route->detailSerial != 0)
            && (detail ? route->detailSerial : route->pageSerial) == serial;
    }
    const auto it = readinessInvalidatedRoutes.find(routeId);
    if (it == readinessInvalidatedRoutes.end()) return false;
    return it->second.session == session
        && detail == (it->second.detailSerial != 0)
        && (detail ? it->second.detailSerial : it->second.pageSerial) == serial;
}

void ExtensionHost::Impl::invalidateCatalogue(const Entry &entry, const std::string &code, bool cancelWire,
                         bool preserveReadinessContext)
{
    if (!preserveReadinessContext) {
        clearReadinessInvalidatedRoutes(entry.manifest.status.id);
    }
    for (const auto &[routeKey, route] : catalogueRoutes) {
        if (route->extension != entry.manifest.status.id) continue;
        route->page.reset();
        route->detail.reset();
    }
    for (const auto *owner : mapKeys(catalogue)) {
        if (const auto it = catalogue.find(owner); it != catalogue.end() && it->second.session.extension == entry.manifest.status.id)
            abandonCatalogue(owner, code, cancelWire);
    }
}

void ExtensionHost::Impl::serviceReadinessChanged(Entry &entry, const std::string &capability)
{
    if (capability == std::string("media.resolve")) {
        const auto readiness = explicitCapabilityReadiness(entry, capability);
        const std::string connectionId = (readiness && readiness->connection)
            ? readiness->connection->id
            : (entry.binding ? entry.binding->id : std::string{});
        if (!readiness || readiness->state == ExtensionReadiness::State::Ready) {
            entry.accountErrors.erase(std::string("media.resolve"));
            refreshServiceRouting(true);
            mediaResolver.notifySourceReadinessChanged(entry.manifest.status.id, connectionId, true, {}, {});
            return;
        }
        std::string code;
        switch (readiness->state) {
        case ExtensionReadiness::State::NeedsSignIn:
            code = std::string("needs_sign_in");
            break;
        case ExtensionReadiness::State::Degraded:
            code = readiness->reason.empty() ? std::string("degraded") : readiness->reason;
            break;
        case ExtensionReadiness::State::Unavailable:
            code = readiness->reason == std::string("storage_unavailable")
                ? readiness->reason : std::string("unavailable");
            break;
        case ExtensionReadiness::State::Ready:
            break;
        }
        const std::vector<Async::RequestId> pendingSpec(entry.speculativeResolves.begin(), entry.speculativeResolves.end());
        for (const auto reqId : pendingSpec) cancel(reqId);
        if (readiness->state == ExtensionReadiness::State::NeedsSignIn)
            refreshServiceRouting(true);
        mediaResolver.notifySourceReadinessChanged(
            entry.manifest.status.id, connectionId, false, code, ExtensionProcess::publicReason(readiness->reason));
        return;
    }
    if (capability != ExtensionCatalogue::capability && capability != ExtensionArtwork::capability) return;
    const auto code = serviceReadiness(entry, capability);
    if (code.empty()) {
        if (capability == ExtensionArtwork::capability && !pendingTrackThumbs.empty()) {
            post([this] { pumpPendingTrackThumbnails(); });
        }
        return;
    }
    if (capability == ExtensionCatalogue::capability) {
        invalidateCatalogue(entry, code, true, /*preserveReadinessContext=*/true);
    } else {
        failPendingTrackThumbs(entry.manifest.status.id);
        for (const auto &[routeKey, routePtr] : catalogueRoutes) {
            auto &route = *routePtr;
            if (route.extension != entry.manifest.status.id || !route.session) continue;
            for (const auto *owner : {&route.pageOwner, &route.detailOwner}) {
                const auto nav = catalogue.find(owner);
                if (nav != catalogue.end()) {
                    nav->second.artwork.clear();
                    nav->second.artworkMediaItems.clear();
                }
            }
            q->catalogueArtworkUpdated({routeKey, 0, {}, {}});
        }
        for (auto request : mapKeys(artwork)) {
            const auto it = artwork.find(request);
            if (it != artwork.end() && it->second.session.extension == entry.manifest.status.id) abandonArtwork(request, code);
        }
    }
}

void ExtensionHost::Impl::sendCatalogue(Entry &entry, CatalogueNavigation &navigation, Json params)
{
    auto &pending = *navigation.pending;
    pending.wireReply.reset();
    entry.idleSince = now();
    // The process assigns a distinct wire id per page. Cancellation addresses
    // the single outstanding page by the original caller's request id.
    entry.process->request(pending.id, navigation.method, std::move(params), ExtensionCatalogue::Wire::deadlineMs,
        [this, key = static_cast<const CatalogueOwner *>(navigation.owner), generation = navigation.generation, requestId = pending.id](auto reply) {
            auto it = catalogue.find(key);
            if (it == catalogue.end() || it->second.generation != generation || !it->second.pending || it->second.pending->id != requestId) return;
            it->second.pending->wireReply.emplace(std::move(reply));
            post([this, key, generation, requestId] { deliverCatalogue(key, generation, requestId); });
        });
}

void ExtensionHost::Impl::deliverCatalogue(const CatalogueOwner *owner, std::uint64_t generation, Async::RequestId request)
{
    using namespace ExtensionCatalogue;
    auto it = catalogue.find(owner);
    if (it == catalogue.end() || it->second.generation != generation || !it->second.pending || it->second.pending->id != request) return;
    auto &nav = it->second;
    auto pending = std::move(*nav.pending);
    nav.pending.reset();
    const auto session = nav.session;
    auto *entry = find(session.extension);
    auto reason = serviceAdmission(entry, session.connection, capability);
    if (reason.empty() && (entry->generation != session.processGeneration || entry->approval.fingerprint != session.fingerprint))
        reason = std::string("stale_connection");
    if (!pending.wireReply->ok()) {
        const std::string wireCode = pending.wireReply->error.code;
        const bool sameLiveSession = entry && entry->enabled && !entry->opening && !entry->removing
            && entry->generation == session.processGeneration
            && entry->approval.fingerprint == session.fingerprint
            && entry->binding == session.connection;
        if (sameLiveSession && (wireCode == std::string("needs_sign_in") || wireCode == std::string("auth_expired"))) {
            reason = wireCode;
        } else if (reason.empty()) {
            if (wireCode == std::string("stale_cursor") && !pending.replay && nav.pagination.canRestart()) {
                pending.replay.emplace();
                pending.replayDeadline = muzaiten::native::Deadline(60000);
                auto params = nav.params;
                params["refresh"] = true;
                nav.pending.emplace(std::move(pending));
                return sendCatalogue(*entry, nav, std::move(params));
            }
            reason = wireCode;
            if (reason == std::string("unknown_item") && !std::holds_alternative<Detail>(pending.query))
                reason = std::string("invalid_catalogue_reply");
        }
    }
    std::optional<Wire::Decoded> decoded;
    if (reason.empty()) {
        decoded = Wire::decode(*pending.wireReply->value, pending.query);
        if (!decoded) reason = std::string("invalid_catalogue_reply");
        else if (pending.replay) {
            using Step = Wire::QueueReplay::Step;
            const auto step = pending.replay->advance(nav.pagination, *decoded);
            if (step == Step::Reject || pending.replayDeadline.hasExpired() || decoded->next == nav.wireCursor) {
                reason = std::string("stale_cursor");
                decoded.reset();
            } else if (step == Step::More) {
                auto params = nav.params;
                params["cursor"] = decoded->next;
                nav.pending.emplace(std::move(pending));
                return sendCatalogue(*entry, nav, std::move(params));
            } else {
                nav.pagination = std::move(pending.replay->fresh);
            }
        } else if (!(reason = nav.pagination.accept(*decoded)).empty()) decoded.reset();
    }
    if (decoded) {
        const auto routing = q->serviceRouting();
        const std::string extId = entry->manifest.status.id;
        const std::string extIdStd = extId;
        const auto recordProvenance = [&](const Item &item) {
            const auto &services = entry->manifest.status.services;
            if (!item.listing) return;
            if (effectiveExtensionScope(*routing, extIdStd, item.source.reportedScope, item.source.ref,
                                        item.listing->source.ref.service)
                != ObservationScope::Public) {
                return;
            }
            if (!isPublicCatalogueListing(services, item)) return;
            Entry::CheckedPublicProvenance prov;
            prov.subjectRef = item.source.ref;
            prov.listingRef = item.listing->source.ref;
            prov.fields = item.fields;
            // Track-only medium_format never enters Recording catalogue evidence.
            prov.fields.mediumFormat = Absent{};
            if (auto *credits = std::get_if<std::vector<Credit>>(&prov.fields.credits)) {
                for (auto &credit : *credits) {
                    if (credit.artist
                        && (effectiveExtensionScope(*routing, extIdStd, credit.artist->reportedScope, credit.artist->ref)
                                != ObservationScope::Public
                            || !isPublicCatalogueArtist(services, *credit.artist))) {
                        credit.artist.reset();
                    }
                }
            }
            if (auto *contributors = std::get_if<std::vector<Contributor>>(&prov.fields.contributors)) {
                for (auto &contributor : *contributors) {
                    if (contributor.artist
                        && (effectiveExtensionScope(*routing, extIdStd, contributor.artist->reportedScope,
                                                    contributor.artist->ref)
                                != ObservationScope::Public
                            || !isPublicCatalogueArtist(services, *contributor.artist))) {
                        contributor.artist.reset();
                    }
                }
            }
            prov.supplier = item.supplier;
            prov.listingForm = item.listing->form;
            prov.listingQuality = item.listing->quality;
            prov.listingIdentifiers = item.listing->identifiers;
            const std::string uri = MediaRef{extIdStd, item.listing->source.ref.key}.toUri();
            if (uri.empty()) return;
            const ExtensionTrackOwnerKey key{
                uri, ObservationScope::Public, extIdStd, {}};
            if (!entry->publicProvenance.contains(key)) {
                constexpr std::size_t maxProvenanceEntries = 4096;
                while (entry->publicProvenanceOrder.size() >= maxProvenanceEntries) {
                    const ExtensionTrackOwnerKey evicted = std::move(entry->publicProvenanceOrder.front());
                    entry->publicProvenanceOrder.pop_front();
                    entry->publicProvenance.erase(evicted);
                    std::scoped_lock lock(publicCache->mutex);
                    publicCache->checkedByOwnerKey.erase(evicted.cacheKey());
                }
                entry->publicProvenanceOrder.push_back(key);
            }
            std::string checkedTitle;
            if (const auto *t = std::get_if<std::string>(&prov.fields.title))
                checkedTitle = plainText(*t);
            if (checkedTitle.empty()) {
                if (const auto *n = std::get_if<std::string>(&prov.fields.name))
                    checkedTitle = plainText(*n);
            }
            std::int64_t checkedDurationMs = 0;
            if (const auto *dur = std::get_if<std::uint64_t>(&prov.fields.durationMs); dur && *dur > 0)
                checkedDurationMs = static_cast<std::int64_t>(*dur);
            {
                std::scoped_lock lock(publicCache->mutex);
                publicCache->checkedByOwnerKey.insert_or_assign(key.cacheKey(), PublicExtensionMetadata{
                    checkedTitle,
                    checkedDurationMs,
                    true,
                });
            }
            entry->publicProvenance.insert_or_assign(key, std::move(prov));
        };
        if (const auto *page = std::get_if<Page>(&decoded->content)) {
            for (const auto &item : page->items) recordProvenance(item);
        } else {
            recordProvenance(std::get<Item>(decoded->content));
            for (const auto &child : decoded->detailItems) recordProvenance(child);
        }
    }
    if (decoded && containsStr(entry->manifest.status.granted, ExtensionArtwork::capability)) {
        const auto issue = [&](Item &item) {
            if (!item.artwork) return;
            item.artwork->handle = muzaiten::native::randomUuidV4();
            nav.artwork.push_back(*item.artwork);
            if (item.isTrackLike() && !item.isBatchWrapper()) {
                const std::string &bareItem = (item.listing && !item.listing->source.ref.key.empty())
                    ? item.listing->source.ref.key
                    : item.source.ref.key;
                if (!bareItem.empty()) {
                    nav.artworkMediaItems.insert_or_assign(item.artwork->handle, bareItem);
                }
            }
        };
        if (auto *page = std::get_if<Page>(&decoded->content)) {
            for (auto &item : page->items) issue(item);
        } else {
            issue(std::get<Item>(decoded->content));
            for (auto &child : decoded->detailItems) issue(child);
        }
    }
    Cursor detailNext;
    // Keep the last accepted cursor and artwork live across failed appends.
    if (decoded && decoded->next.empty()) {
        nav.cursor = {};
        nav.wireCursor.clear();
    }
    if (decoded && !decoded->next.empty()) {
        nav.cursor = muzaiten::native::randomUuidV4();
        nav.wireCursor = std::move(decoded->next);
        if (auto *page = std::get_if<Page>(&decoded->content)) page->next = nav.cursor;
        else detailNext = nav.cursor;
    } else if (nav.artwork.empty() && nav.cursor.empty()) {
        clearCatalogueOwnerHook(nav.owner);
        catalogue.erase(it);
    }
    if (!pending.done) return;
    if (!reason.empty()) pending.done(catalogueFailure(request, std::move(reason)));
    else pending.done({request, 0, Async::Status::Ok, Result{
        session, std::move(decoded->content), decoded->retainedBytes, std::move(decoded->presentation),
        std::move(decoded->detailItems), detailNext, decoded->detailTotalCount, decoded->detailDynamic,
        std::move(decoded->collectionKind), std::move(decoded->ordering)}, {}});
}

Async::RequestId ExtensionHost::Impl::requestCatalogue(CatalogueOwner &owner, const std::string &id, const ExtensionConnectionRef &connection,
                                  ExtensionCatalogue::Query query, ExtensionCatalogue::Reply done)
{
    using namespace ExtensionCatalogue;
    assert(std::this_thread::get_id() == ownerThread);
    const auto requestId = ++nextRequest;
    const auto reject = [&](std::string code) {
        postCatalogueFailure(owner.aliveToken(), requestId, std::move(code), std::move(done));
        return requestId;
    };
    const auto cursor = std::visit([](const auto &input) -> Cursor {
        if constexpr (requires { input.cursor; }) return input.cursor;
        return {};
    }, query);
    if (cursor.empty()) abandonCatalogue(&owner, std::string("stale_navigation"));
    auto wire = Wire::encode(query, connection);
    if (!wire) return reject(std::string("invalid_catalogue_request"));
    auto *entry = find(id);
    if (const auto reason = serviceAdmission(entry, connection, capability); !reason.empty()) return reject(reason);
    const Session session{id, entry->approval.fingerprint, entry->generation, connection};
    auto current = catalogue.find(&owner);
    const auto *detail = std::get_if<Detail>(&query);
    if (!cursor.empty() && (current == catalogue.end() || current->second.pending || current->second.cursor != cursor
            || (detail && current->second.detailKind != detail->kind)
            || current->second.session != session || current->second.method != wire->method || current->second.params != wire->params))
        return reject(std::string("stale_cursor"));
    if (static_cast<std::size_t>(std::ranges::count_if(catalogue, [](const auto &pair) { return pair.second.pending.has_value(); })) >= Wire::maxPending
        || (current == catalogue.end() && catalogue.size() >= Wire::maxNavigations))
        return reject(std::string("extension_busy"));
    if (current == catalogue.end()) {
        bindCatalogueOwnerHook(owner);
        auto scope = wire->params;
        scope.erase("refresh");
        current = catalogue.insert_or_assign(&owner, CatalogueNavigation{
            session, ++nextNavigation, &owner, owner.aliveToken(), wire->method, std::move(scope),
            {}, {}, {}, {}, {}, detail ? std::optional(detail->kind) : std::nullopt, {}}).first;
    } else {
        wire->params["cursor"] = current->second.wireCursor;
    }
    current->second.pending.emplace(CataloguePending{requestId, std::move(query), std::move(done), {}});
    sendCatalogue(*entry, current->second, std::move(wire->params));
    return requestId;
}

void ExtensionHost::Impl::closeCatalogueRoute(const std::string &key)
{
    readinessInvalidatedRoutes.erase(key);
    const auto route = mapTake(catalogueRoutes, key);
    if (!route) return;
    abandonCatalogue(&route->pageOwner, std::string("canceled"));
    abandonCatalogue(&route->detailOwner, std::string("canceled"));
    if (auto *entry = find(route->extension)) {
        entry->idleSince = now();
        syncMaintenanceTimer();
    }
}

void ExtensionHost::Impl::failCatalogueRoute(const std::string &key, std::uint64_t serial, const std::string &code)
{
    closeCatalogueRoute(key);
    q->catalogueUpdated({key, serial, catalogueFailure(0, code)});
}

std::optional<std::string> ExtensionHost::Impl::catalogueReadiness(const Entry &entry)
{
    // A helper-wide failure can be shown while waiting for scoped readiness.
    const bool reported = std::ranges::any_of(entry.manifest.status.readiness, [&](const auto &ready) {
        return ready.capability == ExtensionCatalogue::capability
            && (ready.connection ? ready.connection == entry.binding
                                 : ready.state != ExtensionReadiness::State::Ready);
    });
    if (!reported) return {};
    return serviceReadiness(entry, ExtensionCatalogue::capability);
}

void ExtensionHost::Impl::advanceCatalogueRoute(const std::string &key)
{
    using namespace ExtensionCatalogue;
    const auto route = mapValue(catalogueRoutes, key);
    if (!route) return;
    const auto fail = [&](const std::string &code) { failCatalogueRoute(key, route->openingSerial, code); };
    auto *entry = find(route->extension);
    if (checkingFingerprints && entry && entry->approval.enabled) return;
    if (!entry || !entry->enabled || entry->approval.fingerprint != route->fingerprint
        || !containsStr(entry->manifest.status.granted, capability)
        || std::ranges::none_of(entry->manifest.status.destinations, [&](const auto &candidate) {
            return candidate.id == route->destination;
        })
        || !containsStr(grantFor(entry->manifest, readApproval(settings.setting(approvalKey(route->extension)))), capability))
        return fail(std::string("capability_denied"));
    if (route->session && (!live(*entry, route->session->processGeneration)
            || entry->binding != route->session->connection || entry->opening))
        return fail(std::string("stale_connection"));
    if (!eligible(*entry) || !containsStr(entry->manifest.status.granted, "connections"))
        return fail(std::string("extension_unavailable"));
    if (!backlogsLoaded) {
        if (!error.empty()) fail(std::string("extension_unavailable"));
        return;
    }
    const auto *row = currentConnection(*entry);
    if (!row || row->fingerprint != route->fingerprint) {
        return fail(route->account.empty() ? std::string("needs_sign_in") : std::string("stale_connection"));
    }
    if (route->account.empty()) route->account = row->status.ref.id;
    if (row->status.ref.id != route->account || entry->removing) return fail(std::string("stale_connection"));
    if (!route->processGeneration) {
        if (entry->process && entry->process->running() && entry->process->stopping()) return;
        if (!start(*entry, row->status.ref)) return fail(std::string("extension_unavailable"));
        route->processGeneration = entry->generation;
    }
    if (entry->generation != *route->processGeneration || !entry->process || !entry->process->running())
        return fail(std::string("extension_unavailable"));
    if (entry->reopenRejected) return fail(std::string("stale_connection"));
    if (!entry->process->ready() || entry->opening) return;
    const auto readiness = catalogueReadiness(*entry);
    if (!readiness) {
        if (!route->openingSerial) fail(std::string("extension_unavailable"));
        return;
    }
    if (!readiness->empty()) {
        const auto savedSession = route->session;
        const auto savedPageSerial = route->pageSerial;
        const auto savedDetailSerial = route->detailSerial;
        fail(*readiness);
        if (savedSession) {
            if (readinessInvalidatedRoutes.size() >= 64) readinessInvalidatedRoutes.clear();
            readinessInvalidatedRoutes.insert_or_assign(key, ReadinessInvalidatedRoute{*savedSession, savedPageSerial, savedDetailSerial});
        }
        return;
    }
    if (entry->binding != row->status.ref) return;
    if (route->openingSerial) {
        route->session = Session{route->extension, route->fingerprint, entry->generation, *entry->binding};
        route->deadline.stop();
        const auto serial = std::exchange(route->openingSerial, 0);
        if (route->initialDetail) {
            auto detail = std::exchange(route->initialDetail, std::nullopt);
            sendCatalogueRoute(key, *route, serial, std::move(*detail));
        } else {
            sendCatalogueRoute(key, *route, serial, Browse{route->destination, {}});
        }
    }
}

void ExtensionHost::Impl::openCatalogueRoute(const std::string &key, std::uint64_t serial, std::string extension, std::string destination,
                        std::optional<ExtensionCatalogue::Session> session,
                        std::optional<ExtensionCatalogue::Detail> detail)
{
    using namespace ExtensionCatalogue;
    closeCatalogueRoute(key);
    const auto *entry = find(extension);
    if (!entry || catalogueRoutes.size() >= Wire::maxNavigations)
        return failCatalogueRoute(key, serial, std::string("capability_denied"));
    if (session && (!serviceAdmission(entry, session->connection, capability).empty()
            || entry->generation != session->processGeneration || entry->approval.fingerprint != session->fingerprint))
        return failCatalogueRoute(key, serial, std::string("stale_connection"));
    auto route = std::make_shared<CatalogueRoute>();
    if (session) {
        route->account = session->connection.id;
        route->processGeneration = session->processGeneration;
        route->initialDetail = std::move(detail);
    }
    route->extension = std::move(extension);
    route->destination = std::move(destination);
    // A route opened during verification stays bound to the stored approval.
    route->fingerprint = entry->approval.fingerprint;
    route->openingSerial = serial;
    route->deadline.setLoop(loop);
    route->deadline.setSingleShot(true);
    route->deadline.onTimeout([this, key, serial] {
        const auto current = mapValue(catalogueRoutes, key);
        if (current && current->openingSerial == serial) failCatalogueRoute(key, serial, std::string("extension_unavailable"));
    });
    route->deadline.start(Wire::deadlineMs);
    catalogueRoutes.insert_or_assign(key, std::move(route));
    advanceCatalogueRoute(key);
}

void ExtensionHost::Impl::queryCatalogueRoute(const std::string &key, std::uint64_t serial, ExtensionCatalogue::Query query,
                         const std::string &accountPin)
{
    const auto route = mapValue(catalogueRoutes, key);
    if (route && !accountPin.empty()) {
        const auto connection = q->serviceRouting()->connectionForAccountPin(route->extension, accountPin);
        if (!connection || !route->session || route->session->connection.id != *connection) {
            q->catalogueUpdated({key, serial, catalogueFailure(0, std::string("needs_sign_in"))});
            return;
        }
    }
    if (!route || !route->session) {
        q->catalogueUpdated({key, serial, catalogueFailure(0, std::string("extension_unavailable"))});
        return;
    }
    advanceCatalogueRoute(key);
    if (catalogueRoutes.contains(key)) sendCatalogueRoute(key, *route, serial, std::move(query));
}

void ExtensionHost::Impl::sendCatalogueRoute(const std::string &key, CatalogueRoute &route, std::uint64_t serial, ExtensionCatalogue::Query query)
{
    using namespace ExtensionCatalogue;
    const bool detail = std::holds_alternative<Detail>(query);
    const auto cursor = std::visit([](const auto &input) { return input.cursor; }, query);
    const bool append = !cursor.empty();
    auto &slot = detail ? route.detail : route.page;
    auto &pending = detail ? route.pendingDetail : route.pendingPage;
    auto &activeSerial = detail ? route.detailSerial : route.pageSerial;
    if (const auto *browse = std::get_if<Browse>(&query); browse && browse->destination != route.destination) {
        q->catalogueUpdated({key, serial, catalogueFailure(0, std::string("invalid_catalogue_request"))});
        return;
    }
    if (append && (!slot || pending || cursor != (detail ? slot->detailNext : std::get<Page>(slot->content).next))) {
        q->catalogueUpdated({key, serial, catalogueFailure(0, std::string("stale_cursor"))});
        return;
    }
    if (!detail && !append) closeCatalogueDetail(route);
    const auto previousRequest = slot ? slot->request : 0;
    if (!append) {
        // The view on screen keeps its serial and rows until a reply replaces it.
        if (activeSerial == serial) slot.reset();
    } else if (activeSerial == serial) {
        // Observation requests also fence clients which reuse a serial.
        slot->request = 0;
    }
    pending = requestCatalogue(detail ? route.detailOwner : route.pageOwner, route.extension,
                     route.session->connection, std::move(query), [this, key, serial, detail, append, previousRequest](auto reply) {
        const auto active = mapValue(catalogueRoutes, key);
        if (!active) return;
        auto &expected = detail ? active->pendingDetail : active->pendingPage;
        if (!expected || expected != reply.request) return;
        expected = 0;
        std::optional<Result> accumulated;
        if (reply.ok() && active->session != reply.value->session)
            reply = catalogueFailure(reply.request, std::string("stale_connection"));
        auto &checked = detail ? active->detail : active->page;
        if (append && !checked) reply = catalogueFailure(reply.request, std::string("stale_navigation"));
        constexpr std::size_t kMaxRouteRetainedBytes = 8 * 1024 * 1024;
        if (reply.ok() && append && checked->retainedBytes + reply.value->retainedBytes > kMaxRouteRetainedBytes)
            reply = catalogueFailure(reply.request, std::string("catalogue_limit"));
        if (reply.ok()) {
            (detail ? active->detailSerial : active->pageSerial) = serial;
            auto &delta = *reply.value;
            if (!append) {
                checked.emplace(CatalogueRoute::Checked{delta, reply.request});
            } else {
                checked->request = reply.request;
                checked->retainedBytes += delta.retainedBytes;
                checked->collectionKind = delta.collectionKind;
                checked->ordering = delta.ordering;
                const int offset = int(detail ? checked->detailItems.size() : std::get<Page>(checked->content).items.size());
                // Delta row numbers are page-local. Action identifiers span the whole route.
                auto absolute = delta.presentation.components;
                const auto rebase = [&](auto &self, std::vector<Component> &local, std::vector<Component> &global) -> void {
                    for (std::size_t i = 0; i < local.size(); ++i) {
                        auto &c = global[i];
                        for (int &row : c.rows) row += offset;
                        if (!detail && c.subject) c.subject->row += offset;
                        if (!detail && c.actionRow >= 0) c.actionRow += offset;
                        if (c.kind == Component::Kind::Action) {
                            c.actionIndex += checked->actionCount;
                            local[i].actionIndex = c.actionIndex;
                        }
                        self(self, local[i].children, c.children);
                    }
                };
                rebase(rebase, delta.presentation.components, absolute);
                checked->presentation.components.insert(
                    checked->presentation.components.end(),
                    std::make_move_iterator(absolute.begin()),
                    std::make_move_iterator(absolute.end()));
                if (detail) {
                    checked->detailItems.insert(
                        checked->detailItems.end(), delta.detailItems.begin(), delta.detailItems.end());
                    checked->detailNext = delta.detailNext;
                    checked->detailTotalCount = delta.detailTotalCount;
                    checked->detailDynamic = delta.detailDynamic;
                } else {
                    auto &previous = std::get<Page>(checked->content);
                    const auto &incoming = std::get<Page>(delta.content);
                    previous.items.insert(
                        previous.items.end(), incoming.items.begin(), incoming.items.end());
                    previous.next = incoming.next;
                    previous.totalCount = incoming.totalCount;
                }
                accumulated = *checked;
            }
            const auto count = [&](auto &self, const std::vector<Component> &components) -> void {
                for (const auto &component : components) {
                    checked->actionCount = std::max(checked->actionCount, component.actionIndex);
                    self(self, component.children);
                }
            };
            count(count, delta.presentation.components);
        } else if (append && checked) {
            checked->request = previousRequest;
        }
        q->catalogueUpdated({key, serial, std::move(reply), std::move(accumulated)});
    });
}

void ExtensionHost::Impl::closeCatalogueDetail(CatalogueRoute &route)
{
    route.detailSerial = 0;
    route.pendingDetail = 0;
    route.detail.reset();
    abandonCatalogue(&route.detailOwner, std::string("canceled"));
}

std::expected<const ExtensionCatalogue::Item *, ExtensionCatalogue::ObservationError>
ExtensionHost::Impl::selectedCatalogueItem(const CatalogueRoute &route, const ExtensionCatalogue::ObservationSelection &selection)
{
    using namespace ExtensionCatalogue;
    const bool detailChild = selection.row.has_value() && selection.serial != 0
        && route.pageSerial != selection.serial && route.detailSerial == selection.serial;
    const bool detail = !selection.row || detailChild;
    const auto &checked = detail ? route.detail : route.page;
    if (!route.session || !selection.serial || (detail ? route.detailSerial : route.pageSerial) != selection.serial
        || !checked || !selection.request || checked->request != selection.request)
        return std::unexpected(ObservationError{ObservationError::StaleSelection});
    const auto &session = *route.session;
    auto *entry = find(session.extension);
    if (!serviceAdmission(entry, session.connection, capability).empty()
        || entry->generation != session.processGeneration || entry->approval.fingerprint != session.fingerprint)
        return std::unexpected(ObservationError{ObservationError::StaleSelection});

    const Item *item = nullptr;
    if (detailChild) {
        if (*selection.row < checked->detailItems.size())
            item = &checked->detailItems.at(*selection.row);
    } else if (const auto *page = std::get_if<Page>(&checked->content); page && selection.row) {
        if (*selection.row < page->items.size())
            item = &page->items.at(*selection.row);
    } else if (!selection.row) {
        item = std::get_if<Item>(&checked->content);
    }
    if (!item || item->source.ref != selection.expected.ref || item->kind != selection.expected.kind)
        return std::unexpected(ObservationError{ObservationError::SubjectMismatch});
    return item;
}

const ExtensionCatalogue::Artwork *ExtensionHost::Impl::routeArtwork(CatalogueRoute &route, const ExtensionArtwork::RouteRequest &request)
{
    if (!route.session || !request.serial || (request.detail ? route.detailSerial : route.pageSerial) != request.serial)
        return nullptr;
    auto *entry = find(route.extension);
    const auto &session = *route.session;
    if (!serviceAdmission(entry, session.connection, ExtensionCatalogue::capability).empty()
        || !artworkSessionAdmission(session).empty()) return nullptr;
    const auto nav = catalogue.find(request.detail ? &route.detailOwner : &route.pageOwner);
    if (nav == catalogue.end() || nav->second.session != session || request.handle.empty()) return nullptr;
    const auto found = std::ranges::find(nav->second.artwork, request.handle, &ExtensionCatalogue::Artwork::handle);
    return found == nav->second.artwork.end() ? nullptr : &*found;
}

void ExtensionHost::Impl::requestCatalogueArtwork(ExtensionArtwork::RouteRequest request)
{
    using namespace ExtensionArtwork;
    if (!request.token) return;
    const bool rawMode = request.targetTier > 0;
    const int side = static_cast<int>(request.size);
    if (!rawMode && request.size != Size::Row && request.size != Size::Header && request.size != Size::Detail) {
        q->catalogueArtworkUpdated({request.route, request.token, {}, {}});
        return;
    }
    const auto route = mapValue(catalogueRoutes, request.route);
    const auto *descriptor = route ? routeArtwork(*route, request) : nullptr;
    if (!descriptor) {
        q->catalogueArtworkUpdated({request.route, request.token, {}, {}});
        return;
    }
    if (rawMode) {
        request.cached.reset();
        auto &owner = request.detail ? route->detailOwner : route->pageOwner;
        const int targetSide = std::clamp(request.targetTier, 256, 1200);
        requestArtwork(owner, *route->session, *descriptor,
            [this, request = std::move(request)](auto reply) mutable {
                const auto current = mapValue(catalogueRoutes, request.route);
                if (current) request.serial = request.detail ? current->detailSerial : current->pageSerial;
                if (!reply.ok() || !reply.value || !current || !routeArtwork(*current, request)) {
                    q->catalogueArtworkUpdated({request.route, request.token, {}, {}});
                    return;
                }
                q->catalogueArtworkUpdated({request.route, request.token, {}, {},
                    std::move(reply.value->image.encoded), std::move(reply.value->image.sha256),
                    std::move(reply.value->image.resolvedRef), reply.value->image.provisional});
            },
            std::nullopt, targetSide);
        return;
    }
    const auto key = cacheKey(*route->session, *descriptor, request.size);
    if (key && request.cached && request.cached->key == *key
        && request.cached->rgba.size() == static_cast<std::size_t>(side) * static_cast<std::size_t>(side) * 4u) {
        q->catalogueArtworkUpdated({request.route, request.token, std::move(request.cached->rgba), {}});
        return;
    }
    request.cached.reset();
    auto &owner = request.detail ? route->detailOwner : route->pageOwner;
    const auto size = request.size;
    requestArtwork(owner, *route->session, *descriptor, [this, request = std::move(request), key](auto reply) mutable {
        const auto current = mapValue(catalogueRoutes, request.route);
        // A successful append keeps handles live under the newest serial.
        if (current) request.serial = request.detail ? current->detailSerial : current->pageSerial;
        if (!reply.ok() || !current || !routeArtwork(*current, request)) {
            q->catalogueArtworkUpdated({request.route, request.token, {}, {}});
            return;
        }
        q->catalogueArtworkUpdated({request.route, request.token, std::move(reply.value->image.rendition), key});
    }, size);
}

std::string ExtensionHost::Impl::artworkSessionAdmission(const ExtensionCatalogue::Session &session)
{
    auto *entry = find(session.extension);
    const auto code = serviceAdmission(entry, session.connection, ExtensionArtwork::capability);
    if (!code.empty()) return code;
    if (entry->generation != session.processGeneration || entry->approval.fingerprint != session.fingerprint)
        return std::string("stale_connection");
    return {};
}

std::optional<ExtensionHost::Impl::PlaybackArtwork> ExtensionHost::Impl::checkedPlaybackArtwork()
{
    if (shuttingDown) return {};
    const auto *source = (player != nullptr && playerAlive) ? player->currentServiceArtworkSource() : nullptr;
    if (!source || source->connectionId.empty()) return {};
    const std::string extIdQ = source->extensionId;
    auto *entry = find(extIdQ);
    if (!entry) return {};
    ExtensionCatalogue::Session session{extIdQ, entry->approval.fingerprint, source->processGeneration,
        {source->connectionId, source->connectionGeneration}};
    if (!artworkSessionAdmission(session).empty()) return {};
    const auto &art = source->artwork;
    std::optional<std::vector<std::uint8_t>> shaOpt;
    if (!art.sha256.empty()) {
        if (auto decoded = muzaiten::native::fromHex(art.sha256)) shaOpt = std::move(*decoded);
    }
    ExtensionCatalogue::Artwork descriptor{art.ref,
        std::move(shaOpt),
        art.width ? std::optional{art.width} : std::nullopt, art.height ? std::optional{art.height} : std::nullopt,
        {}};
    return PlaybackArtwork{std::move(session), std::move(descriptor), source->queueOccurrenceId};
}

std::vector<std::uint8_t> ExtensionHost::Impl::scaleRgbaSquare(const std::vector<std::uint8_t> &src, int srcSide, int dstSide)
{
    if (srcSide <= 0 || dstSide <= 0
        || src.size() != static_cast<std::size_t>(srcSide) * static_cast<std::size_t>(srcSide) * 4u)
        return {};
    if (dstSide == srcSide) return src;
    std::vector<std::uint8_t> out(static_cast<std::size_t>(dstSide) * static_cast<std::size_t>(dstSide) * 4u);
    const auto *sp = src.data();
    auto *dp = out.data();
    for (int dy = 0; dy < dstSide; ++dy) {
        const int sy0 = (dy * srcSide) / dstSide;
        const int sy1 = std::max(sy0 + 1, ((dy + 1) * srcSide) / dstSide);
        for (int dx = 0; dx < dstSide; ++dx) {
            const int sx0 = (dx * srcSide) / dstSide;
            const int sx1 = std::max(sx0 + 1, ((dx + 1) * srcSide) / dstSide);
            std::uint64_t r = 0, g = 0, b = 0, a = 0, cnt = 0;
            for (int sy = sy0; sy < sy1 && sy < srcSide; ++sy) {
                const int rowOff = sy * srcSide * 4;
                for (int sx = sx0; sx < sx1 && sx < srcSide; ++sx) {
                    const int off = rowOff + sx * 4;
                    r += sp[off + 0];
                    g += sp[off + 1];
                    b += sp[off + 2];
                    a += sp[off + 3];
                    ++cnt;
                }
            }
            const int doff = (dy * dstSide + dx) * 4;
            if (cnt > 0) {
                dp[doff + 0] = static_cast<std::uint8_t>((r + cnt / 2) / cnt);
                dp[doff + 1] = static_cast<std::uint8_t>((g + cnt / 2) / cnt);
                dp[doff + 2] = static_cast<std::uint8_t>((b + cnt / 2) / cnt);
                dp[doff + 3] = static_cast<std::uint8_t>((a + cnt / 2) / cnt);
            } else {
                dp[doff + 0] = dp[doff + 1] = dp[doff + 2] = dp[doff + 3] = 0;
            }
        }
    }
    return out;
}

bool ExtensionHost::Impl::matchesPlaybackCover(const std::string &extId, const std::string &connId, const std::string &artRef) const
{
    return playbackCover
        && playbackCover->session.extension == extId
        && playbackCover->session.connection.id == connId
        && playbackCover->descriptor.ref == artRef;
}

void ExtensionHost::Impl::deliverSinglePlaybackThumb(const PlaybackArtwork &cover, ExtensionArtwork::Size size,
                                const std::string &sha256Hex, std::vector<TrackThumbCallback> callbacks)
{
    constexpr int srcSide = static_cast<int>(ExtensionArtwork::playbackSize);
    const int dstSide = static_cast<int>(size);
    std::vector<std::uint8_t> scaled = scaleRgbaSquare(playbackCoverRgba, srcSide, dstSide);
    std::optional<ExtensionArtwork::CacheKey> admission;
    if (scaled.size() == static_cast<std::size_t>(dstSide) * static_cast<std::size_t>(dstSide) * 4u) {
        ExtensionCatalogue::Artwork verified = cover.descriptor;
        if (!verified.sha256 && playbackCoverSha256 && playbackCoverSha256->size() == 32) {
            verified.sha256 = playbackCoverSha256;
        }
        if (!verified.sha256 && sha256Hex.size() == 64) {
            if (auto decoded = muzaiten::native::fromHex(sha256Hex); decoded && decoded->size() == 32)
                verified.sha256 = std::move(*decoded);
        }
        admission = ExtensionArtwork::cacheKey(cover.session, verified, size);
    }
    for (auto &cb : callbacks) {
        if (cb) {
            post([cb = std::move(cb), scaled, dstSide, admission]() mutable {
                cb(scaled, scaled.empty() ? 0 : dstSide, admission,
                   scaled.empty() ? std::string("decode_failed") : std::string{});
            });
        }
    }
}

void ExtensionHost::Impl::deliverPlaybackThumbWaiters(const PlaybackArtwork &cover)
{
    if (playbackCoverThumbWaiters.empty()) return;
    auto waiters = std::exchange(playbackCoverThumbWaiters, {});
    for (auto &w : waiters) {
        deliverSinglePlaybackThumb(cover, w.size, w.sha256Hex, std::move(w.callbacks));
    }
}

void ExtensionHost::Impl::failPlaybackThumbWaiters(const std::string &code)
{
    if (playbackCoverThumbWaiters.empty()) return;
    auto waiters = std::exchange(playbackCoverThumbWaiters, {});
    for (auto &w : waiters) {
        for (auto &cb : w.callbacks) {
            if (cb) {
                post([cb = std::move(cb), code]() mutable {
                    cb({}, 0, {}, code);
                });
            }
        }
    }
}

void ExtensionHost::Impl::refreshPlaybackArtwork()
{
    auto checked = checkedPlaybackArtwork();
    if (checked == playbackCover) return;
    const bool hadWaitingCover = !waitingPlaybackCover.empty();
    waitingPlaybackCover = {};
    playbackCoverOfferFresh = false;
    playbackCoverRgba.clear();
    playbackCoverSha256.reset();
    playbackCoverFailureCode.clear();
    failPlaybackThumbWaiters(std::string("canceled"));
    playbackCover = std::move(checked);
    playbackOffer = playbackCover
        ? ExtensionArtwork::PlaybackOffer{muzaiten::native::randomUuidV4(), ExtensionArtwork::cacheKey(
            playbackCover->session, playbackCover->descriptor, ExtensionArtwork::playbackSize)}
        : ExtensionArtwork::PlaybackOffer{};
    if (const auto pending = std::exchange(playbackCoverRequest, 0)) abandonArtwork(pending, std::string("canceled"));
    if (playbackCover) {
        playbackCoverOfferFresh = true;
        const std::string offerHandle = playbackOffer.handle;
        postAfter(std::chrono::milliseconds(50), [this, offerHandle] {
            if (shuttingDown || playbackOffer.handle != offerHandle || !playbackCoverOfferFresh) return;
            playbackCoverOfferFresh = false;
            if (playbackCover && playbackCoverRequest == 0 && waitingPlaybackCover.empty()
                && playbackCoverRgba.empty() && !playbackCoverThumbWaiters.empty()) {
                auto waiters = std::exchange(playbackCoverThumbWaiters, {});
                const std::int64_t deadlineMs = now() + 15000;
                for (auto &w : waiters) {
                    const std::string k = playbackCover->session.extension + '|'
                        + playbackCover->session.connection.id + '|'
                        + playbackCover->descriptor.ref + '|'
                        + std::to_string(static_cast<int>(w.size));
                    PendingTrackThumb job;
                    job.key = k;
                    job.extensionId = playbackCover->session.extension;
                    job.connectionId = playbackCover->session.connection.id;
                    job.artworkRef = playbackCover->descriptor.ref;
                    job.sha256Hex = std::move(w.sha256Hex);
                    job.size = w.size;
                    job.deadlineMs = deadlineMs;
                    job.callbacks = std::move(w.callbacks);
                    pendingTrackThumbs.push_back(std::move(job));
                }
                pumpPendingTrackThumbnails();
            }
        });
    }
    q->playbackArtworkChanged();
    if (hadWaitingCover && !pendingTrackThumbs.empty()) {
        post([this] { pumpPendingTrackThumbnails(); });
    }
}

bool ExtensionHost::Impl::ownsPlaybackArtwork(const std::string &handle)
{
    return playbackCover && handle == playbackOffer.handle && checkedPlaybackArtwork() == playbackCover;
}

void ExtensionHost::Impl::requestPlaybackArtwork(const std::string &handle, std::optional<ExtensionArtwork::CachedRendition> cached)
{
    using namespace ExtensionArtwork;
    playbackCoverOfferFresh = false;
    if (!ownsPlaybackArtwork(handle) || playbackCoverRequest) {
        if (waitingPlaybackCover.empty() && !pendingTrackThumbs.empty()) {
            post([this] { pumpPendingTrackThumbnails(); });
        }
        return;
    }
    waitingPlaybackCover = {};
    const auto key = playbackOffer.key;
    constexpr int side = static_cast<int>(playbackSize);
    constexpr std::size_t expectedBytes = static_cast<std::size_t>(side) * static_cast<std::size_t>(side) * 4u;
    if (key && cached && cached->key == *key && cached->rgba.size() == expectedBytes) {
        playbackCoverRgba = cached->rgba;
        playbackCoverSha256 = playbackCover->descriptor.sha256;
        deliverPlaybackThumbWaiters(*playbackCover);
        q->playbackArtworkReady({handle, std::move(cached->rgba), {},
                                 playbackCover->session.extension, playbackCover->session.connection.id});
        if (!pendingTrackThumbs.empty()) {
            post([this] { pumpPendingTrackThumbnails(); });
        }
        return;
    }
    const auto cover = *playbackCover;
    const std::string thumbKey = cover.session.extension + '|'
        + cover.session.connection.id + '|'
        + cover.descriptor.ref + '|'
        + std::to_string(static_cast<int>(playbackSize));
    if (auto activeIt = activeTrackThumbCallbacks.find(thumbKey); activeIt != activeTrackThumbCallbacks.end()) {
        const auto reqId = ++nextRequest;
        playbackCoverRequest = reqId;
        activeIt->second.push_back([this, reqId, handle, key, cover](std::vector<std::uint8_t> rgba, int outSide,
                                                                  std::optional<ExtensionArtwork::CacheKey> admission,
                                                                  std::string errCode) {
            if (playbackCoverRequest == reqId) playbackCoverRequest = 0;
            if (!ownsPlaybackArtwork(handle)) return;
            if (outSide == side && rgba.size() == expectedBytes) {
                playbackCoverRgba = rgba;
                playbackCoverSha256 = cover.descriptor.sha256;
                playbackCoverFailureCode.clear();
                deliverPlaybackThumbWaiters(cover);
                q->playbackArtworkReady({handle, std::move(rgba), admission ? admission : key,
                                              cover.session.extension, cover.session.connection.id});
            } else {
                const std::string code = errCode.empty() ? std::string("fetch_failed") : errCode;
                playbackCoverFailureCode = code;
                failPlaybackThumbWaiters(code);
            }
        });
        return;
    }
    if (artwork.size() >= ExtensionArtwork::maxPending) {
        waitingPlaybackCover = handle;
        return;
    }
    auto descriptor = cover.descriptor;
    descriptor.handle = handle;
    const auto request = ++nextRequest;
    playbackCoverRequest = request;
    fetchArtwork(request, q, alive.token(), ArtworkKind::Playback, {}, cover.session, descriptor, [this, handle, key, cover](auto reply) {
        if (reply.request == playbackCoverRequest) playbackCoverRequest = 0;
        if (reply.ok() && reply.value && ownsPlaybackArtwork(handle)) {
            std::optional<ExtensionArtwork::CacheKey> admission = key;
            ExtensionCatalogue::Artwork verified = cover.descriptor;
            if (!verified.sha256 && reply.value->image.sha256.size() == 32) {
                verified.sha256 = reply.value->image.sha256;
            }
            if (!admission && verified.sha256) {
                admission = ExtensionArtwork::cacheKey(cover.session, verified, playbackSize);
            }
            if (verified.sha256 && verified.sha256->size() == 32) {
                q->trackThumbnailVerified(cover.session.extension, cover.descriptor.ref,
                                               muzaiten::native::toHex(*verified.sha256));
            }
            playbackCoverRgba = reply.value->image.rendition;
            playbackCoverSha256 = verified.sha256;
            playbackCoverFailureCode.clear();
            deliverPlaybackThumbWaiters(cover);
            q->playbackArtworkReady({handle, std::move(reply.value->image.rendition), admission,
                                          cover.session.extension, cover.session.connection.id});
        } else if (ownsPlaybackArtwork(handle)) {
            const std::string code = reply.error.code.empty() ? std::string("fetch_failed") : reply.error.code;
            playbackCoverFailureCode = code;
            failPlaybackThumbWaiters(code);
        }
    }, playbackSize);
}

void ExtensionHost::Impl::postArtworkFailure(muzaiten::native::AliveToken owner, Async::RequestId request,
                               std::string code, ExtensionArtwork::Reply done)
{
    if (!owner.alive() || !done) return;
    const auto status = code == std::string("canceled") ? Async::Status::Canceled
        : (code == std::string("stale_connection") || code == std::string("stale_navigation"))
            ? Async::Status::Superseded : Async::Status::Failed;
    post([owner = std::move(owner), request, status, code = std::move(code), done = std::move(done)]() mutable {
        if (owner.alive()) done({request, 0, status, {}, {code, "Artwork request did not complete"}});
    });
}

void ExtensionHost::Impl::abandonArtwork(Async::RequestId request, const std::string &code, bool cancelWire)
{
    auto it = artwork.find(request);
    if (it == artwork.end() || !it->second.done || it->second.permit->canceled) return;
    it->second.permit->canceled = true;
    if (it->second.timer) {
        it->second.timer->stop();
        it->second.timer.reset();
    }
    const auto *entry = find(it->second.session.extension);
    const bool sameProcess = entry && entry->generation == it->second.session.processGeneration;
    if (it->second.worker && it->second.rendition) it->second.cancellation = code;
    else finishArtworkFailure(it, code);
    if (cancelWire && sameProcess && entry->process) entry->process->cancel(request);
}

void ExtensionHost::Impl::failTrackThumbJob(PendingTrackThumb &job, const std::string &code)
{
    for (auto &cb : job.callbacks) {
        if (cb) post([cb = std::move(cb), code]() mutable {
            cb({}, 0, {}, code);
        });
    }
    for (auto &w : job.rawCallbacks) {
        if (w.callback) post([cb = std::move(w.callback), code]() mutable {
            cb({}, code);
        });
    }
}

void ExtensionHost::Impl::failPendingTrackThumbs(const std::string &extensionId)
{
    if (pendingTrackThumbs.empty()) return;
    std::vector<PendingTrackThumb> remaining;
    remaining.reserve(pendingTrackThumbs.size());
    for (auto &job : pendingTrackThumbs) {
        if (job.extensionId == extensionId) {
            failTrackThumbJob(job, std::string("extension_unavailable"));
        } else {
            remaining.push_back(std::move(job));
        }
    }
    pendingTrackThumbs = std::move(remaining);
}

std::optional<ExtensionArtworkDescriptor> ExtensionHost::Impl::authorizedAccountAvatar(
    const Entry &entry, const std::string &artworkRef) const
{
    if (artworkRef.empty() || !entry.binding) return std::nullopt;
    if (entry.accountAvatar && entry.accountAvatar->ref == artworkRef) return entry.accountAvatar;
    if (const auto it = entry.listedAccountAvatars.find(artworkRef); it != entry.listedAccountAvatars.end()) {
        return it->second;
    }
    return std::nullopt;
}

void ExtensionHost::Impl::retireUnauthorizedAccountAvatars(const Entry &entry, const std::string &code)
{
    const std::string extId = entry.manifest.status.id;
    for (const auto request : mapKeys(artwork)) {
        const auto it = artwork.find(request);
        if (it == artwork.end() || it->second.kind != ArtworkKind::AccountAvatar
            || it->second.session.extension != extId) continue;
        if (!entry.binding || *entry.binding != it->second.session.connection
            || !authorizedAccountAvatar(entry, it->second.descriptor.ref)) {
            abandonArtwork(request, code);
        }
    }
    if (pendingTrackThumbs.empty()) return;
    std::vector<PendingTrackThumb> remaining;
    remaining.reserve(pendingTrackThumbs.size());
    for (auto &job : pendingTrackThumbs) {
        if (job.accountAvatarMode && job.extensionId == extId
            && (!entry.binding || entry.binding->id != job.connectionId
                || !authorizedAccountAvatar(entry, job.artworkRef))) {
            failTrackThumbJob(job, code);
        } else {
            remaining.push_back(std::move(job));
        }
    }
    pendingTrackThumbs = std::move(remaining);
}

void ExtensionHost::Impl::pumpPendingTrackThumbnails()
{
    using namespace ExtensionArtwork;
    if (shuttingDown || !waitingPlaybackCover.empty()) return;
    constexpr std::size_t bulkLimit = static_cast<std::size_t>(
        std::max(1, ExtensionArtwork::maxPending - ExtensionArtwork::reservedPrioritySlots));
    const auto takePendingAt = [&](std::size_t pos) {
        PendingTrackThumb taken = std::move(pendingTrackThumbs[pos]);
        pendingTrackThumbs.erase(pendingTrackThumbs.begin() + static_cast<std::ptrdiff_t>(pos));
        return taken;
    };
    std::size_t idx = 0;
    while (idx < pendingTrackThumbs.size() && artwork.size() < ExtensionArtwork::maxPending) {
        // Reserve 2 slots for P0 (Playback / highPriority track art).
        if (!pendingTrackThumbs.at(idx).highPriority && artwork.size() >= bulkLimit) {
            ++idx;
            continue;
        }
        const std::string extId = pendingTrackThumbs.at(idx).extensionId;
        if (!pendingTrackThumbs.at(idx).highPriority && hasForegroundMediaResolve(extId)) {
            ++idx;
            continue;
        }
        auto *entry = find(extId);
        const bool startingOrRunning = entry && entry->enabled && !entry->blocked && !entry->removing
            && containsStr(entry->manifest.status.granted, ExtensionArtwork::capability)
            && entry->process && entry->process->running();
        if (!startingOrRunning) {
            PendingTrackThumb job = takePendingAt(idx);
            failTrackThumbJob(job, std::string("extension_unavailable"));
            continue;
        }
        if (!entry->binding) {
            ++idx;
            continue;
        }
        const ExtensionConnectionRef conn = *entry->binding;
        if (conn.id != pendingTrackThumbs.at(idx).connectionId) {
            auto job = takePendingAt(idx);
            failTrackThumbJob(job, std::string("stale_connection"));
            continue;
        }
        ExtensionCatalogue::Session session{extId, entry->approval.fingerprint, entry->generation, conn};
        const std::string admissionErr = artworkSessionAdmission(session);
        if (!admissionErr.empty()) {
            const bool hasArtworkReadiness = std::ranges::any_of(entry->manifest.status.readiness,
                [&](const ExtensionReadiness &r) {
                    return r.capability == ExtensionArtwork::capability
                        && (!r.connection || *r.connection == conn);
                });
            // Keep queued while the helper finishes handshake and reports resource.fetch readiness.
            if (admissionErr == std::string("extension_unavailable")
                || (admissionErr == std::string("unavailable") && !hasArtworkReadiness)) {
                ++idx;
                continue;
            }
            PendingTrackThumb job = takePendingAt(idx);
            failTrackThumbJob(job, admissionErr);
            continue;
        }
        PendingTrackThumb job = takePendingAt(idx);
        if (job.rawBytesMode) {
            std::optional<ExtensionArtworkDescriptor> authorizedAvatar;
            if (job.accountAvatarMode) {
                authorizedAvatar = authorizedAccountAvatar(*entry, job.artworkRef);
                if (!authorizedAvatar) {
                    failTrackThumbJob(job, std::string("stale_connection"));
                    continue;
                }
            }
            if (activeRawArtworkCallbacks.contains(job.key)) {
                auto &waiters = *activeRawArtworkCallbacks[job.key];
                for (auto &cb : job.rawCallbacks) waiters.push_back(std::move(cb));
                continue;
            }
            std::optional<std::vector<std::uint8_t>> shaOpt;
            if (job.sha256Hex.size() == 64) {
                if (auto decoded = muzaiten::native::fromHex(job.sha256Hex); decoded && decoded->size() == 32)
                    shaOpt = std::move(*decoded);
            }
            if (!shaOpt && authorizedAvatar && authorizedAvatar->sha256) {
                shaOpt = authorizedAvatar->sha256;
            }
            ExtensionCatalogue::Artwork descriptor{
                job.artworkRef, shaOpt,
                authorizedAvatar ? authorizedAvatar->width : std::nullopt,
                authorizedAvatar ? authorizedAvatar->height : std::nullopt,
                muzaiten::native::randomUuidV4(),
                authorizedAvatar ? authorizedAvatar->provisional : false,
            };
            auto waiters = std::make_shared<std::vector<RawArtworkWaiter>>(std::move(job.rawCallbacks));
            activeRawArtworkCallbacks.insert_or_assign(job.key, waiters);
            const auto req = ++nextRequest;
            const int targetSide = job.accountAvatarMode
                ? std::clamp(job.targetTier > 0 ? job.targetTier : 128, 64, 512)
                : std::clamp(job.targetTier > 0 ? job.targetTier : 256, 256, 1200);
            const std::string rawKey = job.key;
            const ArtworkKind kind = job.accountAvatarMode ? ArtworkKind::AccountAvatar : ArtworkKind::TrackThumbnail;
            fetchArtwork(req, q, alive.token(), kind, {}, session, descriptor,
                [this, rawKey, waiters](auto reply) mutable {
                    // A withdrawn group may have been replaced under the same locator.
                    if (mapValue(activeRawArtworkCallbacks, rawKey) != waiters) return;
                    activeRawArtworkCallbacks.erase(rawKey);
                    auto callbacks = std::move(*waiters);
                    ExtensionArtwork::VerifiedBytes out;
                    std::string errCode;
                    if (reply.ok() && reply.value && !reply.value->image.encoded.empty()) {
                        out.encoded = std::move(reply.value->image.encoded);
                        out.sha256 = std::move(reply.value->image.sha256);
                        out.mime = std::move(reply.value->image.mime);
                        out.width = reply.value->image.width;
                        out.height = reply.value->image.height;
                        out.resolvedRef = std::move(reply.value->image.resolvedRef);
                        out.provisional = reply.value->image.provisional;
                    } else if (!reply.ok()) {
                        errCode = reply.error.code.empty() ? std::string("fetch_failed") : reply.error.code;
                    } else {
                        errCode = std::string("decode_failed");
                    }
                    for (auto &w : callbacks) {
                        if (w.callback) w.callback(out, errCode);
                    }
                },
                std::nullopt, targetSide, job.mediaItem, job.highPriority);
            continue;
        }
        if (static_cast<int>(job.size) <= static_cast<int>(ExtensionArtwork::playbackSize)
            && matchesPlaybackCover(extId, conn.id, job.artworkRef)) {
            if (!playbackCoverRgba.empty()) {
                deliverSinglePlaybackThumb(*playbackCover, job.size, job.sha256Hex, std::move(job.callbacks));
                continue;
            }
            if (!playbackCoverFailureCode.empty()) {
                const std::string code = playbackCoverFailureCode;
                for (auto &cb : job.callbacks) {
                    if (cb) post([cb = std::move(cb), code]() mutable {
                        cb({}, 0, {}, code);
                    });
                }
                continue;
            }
            if (playbackCoverRequest != 0 || !waitingPlaybackCover.empty() || playbackCoverOfferFresh) {
                playbackCoverThumbWaiters.push_back({job.size, std::move(job.sha256Hex), std::move(job.callbacks)});
                continue;
            }
        }
        if (activeTrackThumbCallbacks.contains(job.key)) {
            auto &waiters = activeTrackThumbCallbacks[job.key];
            for (auto &cb : job.callbacks) waiters.push_back(std::move(cb));
            continue;
        }
        std::optional<std::vector<std::uint8_t>> shaOpt;
        if (job.sha256Hex.size() == 64) {
            if (auto decoded = muzaiten::native::fromHex(job.sha256Hex); decoded && decoded->size() == 32)
                shaOpt = std::move(*decoded);
        }
        ExtensionCatalogue::Artwork descriptor{job.artworkRef, shaOpt, std::nullopt, std::nullopt, muzaiten::native::randomUuidV4()};
        activeTrackThumbCallbacks.insert_or_assign(job.key, std::move(job.callbacks));
        const auto req = ++nextRequest;
        const Size size = job.size;
        const int side = static_cast<int>(size);
        const std::string thumbKey = job.key;
        fetchArtwork(req, q, alive.token(), ArtworkKind::TrackThumbnail, {}, session, descriptor, [this, thumbKey, session, descriptor, size, side](auto reply) mutable {
            auto callbacks = mapTake(activeTrackThumbCallbacks, thumbKey);
            std::vector<std::uint8_t> rgba;
            int outSide = 0;
            std::optional<ExtensionArtwork::CacheKey> admission;
            std::string errCode;
            const std::size_t expectedBytes = static_cast<std::size_t>(side) * static_cast<std::size_t>(side) * 4u;
            if (reply.ok() && reply.value && reply.value->image.rendition.size() == expectedBytes) {
                rgba = std::move(reply.value->image.rendition);
                outSide = side;
                ExtensionCatalogue::Artwork verified = descriptor;
                if (!verified.sha256 && reply.value->image.sha256.size() == 32) {
                    verified.sha256 = reply.value->image.sha256;
                }
                if (verified.sha256 && verified.sha256->size() == 32) {
                    q->trackThumbnailVerified(session.extension, descriptor.ref,
                                                   muzaiten::native::toHex(*verified.sha256));
                }
                admission = ExtensionArtwork::cacheKey(session, verified, size);
            } else if (!reply.ok()) {
                errCode = reply.error.code.empty() ? std::string("fetch_failed") : reply.error.code;
            } else {
                errCode = std::string("decode_failed");
            }
            for (auto &cb : callbacks) {
                if (cb) cb(rgba, outSide, admission, errCode);
            }
        }, size);
    }
}

void ExtensionHost::Impl::releaseArtworkSlot(std::unordered_map<Async::RequestId, ArtworkPending>::iterator it)
{
    const bool awaiting = it->second.awaitingFetch;
    const auto session = it->second.session;
    artwork.erase(it);
    if (awaiting && !shuttingDown) {
        post([this, session] { dispatchPinnedArtwork(session); });
    }
    if (!waitingPlaybackCover.empty()) {
        post([this] {
            if (!shuttingDown && !waitingPlaybackCover.empty())
                requestPlaybackArtwork(std::exchange(waitingPlaybackCover, {}), {});
        });
        return;
    }
    if (!pendingTrackThumbs.empty()) {
        post([this] { pumpPendingTrackThumbnails(); });
    }
}

void ExtensionHost::Impl::finishArtworkFailure(std::unordered_map<Async::RequestId, ArtworkPending>::iterator it, std::string code)
{
    const auto request = it->first;
    auto done = std::move(it->second.done);
    const auto owner = it->second.rendition ? alive.token() : it->second.owner;
    if (!it->second.worker) releaseArtworkSlot(it);
    postArtworkFailure(owner, request, std::move(code), std::move(done));
}

void ExtensionHost::Impl::abandonNavigationArtwork(const void *owner, const std::string &code, bool cancelWire)
{
    for (auto request : mapKeys(artwork)) {
        const auto it = artwork.find(request);
        if (it != artwork.end() && it->second.key == owner) abandonArtwork(request, code, cancelWire);
    }
}

std::string ExtensionHost::Impl::artworkAdmission(const ArtworkPending &pending)
{
    if (!pending.owner.alive()) return std::string("stale_navigation");
    switch (pending.kind) {
    case ArtworkKind::Catalogue: {
        if (!pending.navigation) return std::string("stale_navigation");
        const auto current = catalogue.find(static_cast<const CatalogueOwner *>(pending.key));
        if (current == catalogue.end() || current->second.generation != *pending.navigation)
            return std::string("stale_navigation");
        break;
    }
    case ArtworkKind::Playback:
        if (!ownsPlaybackArtwork(pending.descriptor.handle))
            return std::string("stale_connection");
        break;
    case ArtworkKind::TrackThumbnail: {
        auto *entry = find(pending.session.extension);
        if (!entry || !entry->binding || *entry->binding != pending.session.connection)
            return std::string("stale_connection");
        break;
    }
    case ArtworkKind::AccountAvatar: {
        auto *entry = find(pending.session.extension);
        if (!entry || !entry->binding || *entry->binding != pending.session.connection
            || !authorizedAccountAvatar(*entry, pending.descriptor.ref))
            return std::string("stale_connection");
        break;
    }
    }
    if (pending.permit->deadline.hasExpired()) return std::string("timeout");
    return artworkSessionAdmission(pending.session);
}

void ExtensionHost::Impl::artworkWireRequest(Async::RequestId request, const ArtworkPending &pending, const std::string &method,
                        Json params)
{
    auto *entry = find(pending.session.extension);
    entry->process->request(request, method, std::move(params), static_cast<int>(pending.permit->deadline.remainingTimeMs()),
        [this, request](auto reply) {
            post([this, request, reply = std::move(reply)]() mutable {
                artworkWireReply(request, std::move(reply));
            });
        });
}

// Root checks run concurrently. Only initial dispatch is ordered, never
// provider replies, verification or delivery. Playback bypasses this queue.
void ExtensionHost::Impl::dispatchPinnedArtwork(ExtensionCatalogue::Session session)
{
    if (shuttingDown) return;
    const bool pauseBackground = hasForegroundMediaResolve(session.extension);
    auto ids = mapKeys(artwork);
    std::sort(ids.begin(), ids.end());
    for (const auto id : ids) {
        auto it = artwork.find(id);
        if (it == artwork.end() || !it->second.awaitingFetch || !it->second.done || it->second.permit->canceled
            || it->second.kind == ArtworkKind::Playback || it->second.session != session) continue;
        if (pauseBackground && !it->second.highPriority) continue;
        if (!it->second.root) break;
        const auto reason = artworkAdmission(it->second);
        if (!reason.empty()) abandonArtwork(id, reason, false);
        else sendArtworkFetch(id, it->second);
    }
}

void ExtensionHost::Impl::resumePausedArtworkForExtension(const std::string &extensionId)
{
    if (shuttingDown || hasForegroundMediaResolve(extensionId)) return;
    std::vector<ExtensionCatalogue::Session> sessions;
    for (const auto &[_, pending] : artwork) {
        if (pending.awaitingFetch && pending.done && !pending.permit->canceled
            && pending.session.extension == extensionId
            && std::ranges::find(sessions, pending.session) == sessions.end()) {
            sessions.push_back(pending.session);
        }
    }
    for (const auto &session : sessions) {
        dispatchPinnedArtwork(session);
    }
    if (!pendingTrackThumbs.empty()) {
        pumpPendingTrackThumbnails();
    }
}

void ExtensionHost::Impl::artworkRootReady(Async::RequestId id, ArtworkPending &job, std::shared_ptr<const ExtensionArtwork::Root> root)
{
    job.root = std::move(root);
    if (job.kind == ArtworkKind::Playback) sendArtworkFetch(id, job);
    else dispatchPinnedArtwork(job.session);
}

void ExtensionHost::Impl::sendArtworkFetch(Async::RequestId id, ArtworkPending &job)
{
    job.awaitingFetch = false;
    auto params = job.session.connection.toJson();
    params["ticket"] = job.ticket;
    if (!job.descriptor.ref.empty()) {
        params["ref"] = job.descriptor.ref;
    }
    if (!job.mediaItem.empty()) {
        params["item"] = job.mediaItem;
    }
    int requestedTargetSide = 0;
    if (job.targetSide > 0) {
        requestedTargetSide = (job.kind == ArtworkKind::AccountAvatar)
            ? std::clamp(job.targetSide, 64, 512)
            : std::clamp(job.targetSide, 256, 1200);
    } else if (job.rendition) {
        requestedTargetSide = std::clamp(static_cast<int>(*job.rendition), 256, 1200);
    }
    job.requestedTargetSide = requestedTargetSide;
    if (requestedTargetSide > 0) {
        params["target_side"] = requestedTargetSide;
    }
    artworkWireRequest(id, job, ExtensionArtwork::capability, std::move(params));
}

void ExtensionHost::Impl::artworkWireReply(Async::RequestId request, Async::Result<Json> reply)
{
    auto it = artwork.find(request);
    if (it == artwork.end() || !it->second.done || it->second.permit->canceled) return;
    auto &pending = it->second;
    auto code = artworkAdmission(pending);
    if (code.empty() && !reply.ok()) code = reply.error.code;
    if (!code.empty()) {
        abandonArtwork(request, code);
        return;
    }
    auto file = ExtensionArtwork::stagedFile(*reply.value, pending.ticket, code);
    if (!file) {
        abandonArtwork(request, code);
        return;
    }
    std::string replyRef;
    if (const Json *refVal = muzaiten::native::findField(*reply.value, "ref"); refVal && !refVal->is_null()) {
        if (!refVal->is_string()) {
            abandonArtwork(request, std::string("invalid_resource_reply"));
            return;
        }
        replyRef = muzaiten::native::trimUnicode(refVal->get_ref<const std::string &>());
        if (replyRef.size() > 512
            || replyRef.find('\0') != std::string::npos || replyRef.find("://") != std::string::npos) {
            abandonArtwork(request, std::string("invalid_resource_reply"));
            return;
        }
    }
    const bool replyProvisional = muzaiten::native::getBool(*reply.value, "provisional", false);
    const bool refChangedByExtension = !replyRef.empty() && replyRef != pending.descriptor.ref;
    pending.replyResolvedRef = replyRef.empty() ? pending.descriptor.ref : replyRef;
    pending.replyProvisional = replyProvisional;

    auto verifyDescriptor = pending.descriptor;
    if ((pending.requestedTargetSide > 0 && pending.requestedTargetSide < 1200)
        || refChangedByExtension) {
        // Downsized variants or healed refs legitimately differ in digest and pixel
        // dimensions from the original catalogue descriptor; file.sha256 from
        // resource.fetch still enforces staged-file integrity.
        verifyDescriptor.sha256.reset();
        verifyDescriptor.width.reset();
        verifyDescriptor.height.reset();
    }
    runArtworkWorker(request, pending,
        [root = std::move(pending.root), file = std::move(*file), descriptor = std::move(verifyDescriptor),
         permit = pending.permit, rendition = pending.rendition] {
            return ExtensionArtwork::verify(*root, file, descriptor, *permit, rendition);
        }, [this](auto id, auto &job, ExtensionArtwork::CheckedImage checked) {
            if (!checked.error.empty()) {
                if (checked.error == std::string("invalid_resource_source")) {
                    if (auto *entry = find(job.session.extension)) entry->artworkRoot.reset();
                }
                abandonArtwork(id, checked.error);
                return;
            }
            if (auto *entry = find(job.session.extension);
                entry && entry->generation == job.session.processGeneration
                && entry->process && entry->process->running()) {
                auto params = job.session.connection.toJson();
                params["ticket"] = job.ticket;
                entry->process->request(++nextRequest, std::string("resource.consumed"), std::move(params),
                                        ExtensionArtwork::deadlineMs, [](auto) {});
            }
            checked.image.resolvedRef = std::move(job.replyResolvedRef);
            checked.image.provisional = job.replyProvisional;
            if (job.timer) {
                job.timer->stop();
                job.timer.reset();
            }
            auto delivered = std::move(job);
            releaseArtworkSlot(artwork.find(id));
            delivered.done({id, 0, Async::Status::Ok,
                ExtensionArtwork::Result{std::move(delivered.session), delivered.descriptor.handle,
                                         std::move(checked.image)}, {}});
        });
}

Async::RequestId ExtensionHost::Impl::requestArtwork(CatalogueOwner &owner, const ExtensionCatalogue::Session &session,
                                const ExtensionCatalogue::Artwork &descriptor, ExtensionArtwork::Reply done,
                                std::optional<ExtensionArtwork::Size> rendition,
                                int targetSide)
{
    assert(std::this_thread::get_id() == ownerThread);
    const auto request = ++nextRequest;
    const auto reject = [&](std::string code) {
        postArtworkFailure((rendition || targetSide > 0) ? alive.token() : owner.aliveToken(), request, std::move(code), std::move(done));
        return request;
    };
    if (!done) return request;
    const auto code = serviceAdmission(find(session.extension), session.connection, ExtensionArtwork::capability);
    if (!code.empty()) return reject(code);
    const auto current = catalogue.find(&owner);
    if (current == catalogue.end() || current->second.session != session || descriptor.handle.empty()
        || std::ranges::find(current->second.artwork, descriptor) == current->second.artwork.end())
        return reject(std::string("stale_navigation"));
    const std::string mediaItem = mapValue(current->second.artworkMediaItems, descriptor.handle);
    fetchArtwork(request, &owner, owner.aliveToken(), ArtworkKind::Catalogue, current->second.generation, session, descriptor, std::move(done), rendition, targetSide, mediaItem);
    return request;
}

void ExtensionHost::Impl::fetchArtwork(Async::RequestId request, const void *key, muzaiten::native::AliveToken owner,
                  ArtworkKind kind, std::optional<std::uint64_t> navigation,
                  const ExtensionCatalogue::Session &session, const ExtensionCatalogue::Artwork &descriptor,
                  ExtensionArtwork::Reply done, std::optional<ExtensionArtwork::Size> rendition,
                  int targetSide, std::string mediaItem, bool highPriority)
{
    if (artwork.size() >= ExtensionArtwork::maxPending) {
        postArtworkFailure((rendition || targetSide > 0) ? alive.token() : owner, request, std::string("resource_busy"), std::move(done));
        return;
    }
    auto timer = std::make_shared<muzaiten::native::NativeTimer>(*loop);
    timer->setSingleShot(true);
    timer->onTimeout([this, request] { abandonArtwork(request, std::string("timeout")); });
    const bool effectiveHighPriority = highPriority || kind == ArtworkKind::Playback;
    auto pending = artwork.insert_or_assign(request, ArtworkPending{key, std::move(owner), kind, navigation, session, descriptor,
        muzaiten::native::randomUuidV4(), std::move(done),
        std::make_shared<ExtensionArtwork::Permit>(), {}, timer, false, rendition, {}, targetSide, 0,
        std::move(mediaItem), {}, false, true, effectiveHighPriority}).first;
    timer->start(ExtensionArtwork::deadlineMs);
    auto *entry = find(session.extension);
    entry->idleSince = now();
    const std::string cachePath = 
        (std::filesystem::path(paths.cacheRoot) / session.extension).string();
    if (entry->artworkRoot && entry->artworkRootGeneration == entry->generation
        && ExtensionArtwork::rootMatchesPath(*entry->artworkRoot, cachePath)) {
        artworkRootReady(request, pending->second, entry->artworkRoot);
        return;
    }
    entry->artworkRoot.reset();
    runArtworkWorker(request, pending->second,
        [path = cachePath, permit = pending->second.permit] {
            return ExtensionArtwork::pinRoot(path, *permit);
        }, [this](auto id, auto &job, std::shared_ptr<const ExtensionArtwork::Root> root) {
            if (!root) {
                abandonArtwork(id, std::string("resource_cache_unavailable"));
                return;
            }
            if (auto *current = find(job.session.extension);
                current && current->generation == job.session.processGeneration) {
                current->artworkRoot = root;
                current->artworkRootGeneration = current->generation;
            }
            artworkRootReady(id, job, std::move(root));
        });
}

Async::RequestId ExtensionHost::requestCatalogue(CatalogueOwner &owner, const std::string &id, const ExtensionConnectionRef &connection,
                                                 ExtensionCatalogue::Query query, ExtensionCatalogue::Reply done)
{
    return d->requestCatalogue(owner, id, connection, std::move(query), std::move(done));
}
Async::RequestId ExtensionHost::requestArtwork(CatalogueOwner &owner, const ExtensionCatalogue::Session &session,
                                               const ExtensionCatalogue::Artwork &artwork, ExtensionArtwork::Reply done)
{
    return d->requestArtwork(owner, session, artwork, std::move(done));
}
std::optional<ExtensionArtwork::CacheKey> ExtensionHost::trackThumbnailCacheKey(
    const std::string &extensionId, const std::string &connectionId, const std::string &artworkRef, const std::string &sha256Hex,
    ExtensionArtwork::Size size) const
{
    using namespace ExtensionArtwork;
    if (extensionId.empty() || artworkRef.empty() || sha256Hex.size() != 64 || d->shuttingDown) {
        return std::nullopt;
    }
    const auto digest = muzaiten::native::fromHex(sha256Hex);
    if (!digest || digest->size() != 32) return std::nullopt;
    const auto *entry = d->find(extensionId);
    if (!entry || !entry->enabled || entry->removing
        || entry->approval.fingerprint != entry->manifest.fingerprint) return std::nullopt;
    const auto current = serviceRouting()->connectionForAccountPin(extensionId, connectionId);
    if (!current) return std::nullopt;
    const auto *stored = d->currentConnection(*entry);
    const auto conn = entry->binding.value_or(stored ? stored->status.ref : ExtensionConnectionRef{});
    if (!current->empty() && conn.id != *current) return std::nullopt;
    if (conn.id.empty()) return std::nullopt;
    ExtensionCatalogue::Session session{extensionId, entry->approval.fingerprint, entry->generation, conn};
    ExtensionCatalogue::Artwork descriptor{artworkRef, *digest, std::nullopt, std::nullopt, {}};
    return ExtensionArtwork::cacheKey(session, descriptor, size);
}

Async::RequestId ExtensionHost::requestTrackThumbnail(
    const std::string &extensionId, const std::string &connectionId, const std::string &artworkRef,
    std::function<void(std::vector<std::uint8_t>, int, std::optional<ExtensionArtwork::CacheKey>)> done,
    const std::string &sha256Hex,
    ExtensionArtwork::Size size)
{
    if (!done) return 0;
    return requestTrackThumbnailDetailed(
        extensionId, connectionId, artworkRef,
        [done = std::move(done)](std::vector<std::uint8_t> rgba, int side, std::optional<ExtensionArtwork::CacheKey> key, std::string) mutable {
            done(std::move(rgba), side, std::move(key));
        },
        sha256Hex, size);
}

Async::RequestId ExtensionHost::requestTrackThumbnailDetailed(
    const std::string &extensionId, const std::string &connectionId, const std::string &artworkRef,
    std::function<void(std::vector<std::uint8_t>, int, std::optional<ExtensionArtwork::CacheKey>, std::string)> done,
    const std::string &sha256Hex,
    ExtensionArtwork::Size size)
{
    using namespace ExtensionArtwork;
    const auto fail = [this, &done](std::string code) -> Async::RequestId {
        if (done) {
            d->post([done = std::move(done), code = std::move(code)]() mutable {
                done({}, 0, {}, std::move(code));
            });
        }
        return 0;
    };
    if (!done) return 0;
    if (extensionId.empty() || artworkRef.empty()) {
        return fail(std::string("invalid_ref"));
    }
    if (d->shuttingDown) {
        return fail(std::string("extension_unavailable"));
    }
    auto *entry = d->find(extensionId);
    if (!entry || !entry->enabled || entry->blocked || entry->removing
        || !containsStr(entry->manifest.status.granted, ExtensionArtwork::capability)) {
        return fail(std::string("extension_unavailable"));
    }
    const auto current = serviceRouting()->connectionForAccountPin(extensionId, connectionId);
    if (!current) {
        return fail(std::string("stale_connection"));
    }
    ExtensionConnectionRef conn;
    if (entry->binding && entry->process && entry->process->running()) {
        conn = *entry->binding;
        ExtensionCatalogue::Session session{extensionId, entry->approval.fingerprint, entry->generation, conn};
        const std::string admissionErr = d->artworkSessionAdmission(session);
        const bool hasArtworkReadiness = std::ranges::any_of(entry->manifest.status.readiness,
            [&](const ExtensionReadiness &r) {
                return r.capability == ExtensionArtwork::capability
                    && (!r.connection || *r.connection == conn);
            });
        if (!admissionErr.empty() && admissionErr != std::string("extension_unavailable")
            && !(admissionErr == std::string("unavailable") && !hasArtworkReadiness)) {
            return fail(admissionErr);
        }
    } else {
        const auto *storedConn = d->currentConnection(*entry);
        const bool hasStoredConn = storedConn && storedConn->fingerprint == entry->manifest.fingerprint;
        if (!hasStoredConn || (!current->empty() && storedConn->status.ref.id != *current)) {
            return fail(std::string("extension_unavailable"));
        }
        if (!d->start(*entry, storedConn->status.ref)) {
            return fail(std::string("extension_unavailable"));
        }
        conn = storedConn->status.ref;
    }
    if (!current->empty() && conn.id != *current) {
        return fail(std::string("stale_connection"));
    }
    if (static_cast<int>(size) <= static_cast<int>(ExtensionArtwork::playbackSize)
        && d->matchesPlaybackCover(extensionId, conn.id, artworkRef)) {
        if (!d->playbackCoverRgba.empty()) {
            d->deliverSinglePlaybackThumb(*d->playbackCover, size, sha256Hex, {std::move(done)});
            return ++d->nextRequest;
        }
        if (!d->playbackCoverFailureCode.empty()) {
            return fail(d->playbackCoverFailureCode);
        }
        if (d->playbackCoverRequest != 0 || !d->waitingPlaybackCover.empty() || d->playbackCoverOfferFresh) {
            d->playbackCoverThumbWaiters.push_back({size, sha256Hex, {std::move(done)}});
            return ++d->nextRequest;
        }
    }
    const std::string key = extensionId + '|' + conn.id + '|'
        + artworkRef + '|' + std::to_string(static_cast<int>(size));
    if (const auto activeIt = d->activeTrackThumbCallbacks.find(key); activeIt != d->activeTrackThumbCallbacks.end()) {
        activeIt->second.push_back(std::move(done));
        return ++d->nextRequest;
    }
    for (auto &queued : d->pendingTrackThumbs) {
        if (queued.key == key) {
            if (queued.sha256Hex.empty() && sha256Hex.size() == 64) queued.sha256Hex = sha256Hex;
            queued.callbacks.push_back(std::move(done));
            return ++d->nextRequest;
        }
    }
    if (d->pendingTrackThumbs.size() >= 256) {
        return fail(std::string("resource_busy"));
    }
    Impl::PendingTrackThumb job;
    job.key = key;
    job.extensionId = extensionId;
    job.connectionId = conn.id;
    job.artworkRef = artworkRef;
    job.sha256Hex = sha256Hex;
    job.size = size;
    job.deadlineMs = now() + 20000;
    job.callbacks.push_back(std::move(done));
    d->pendingTrackThumbs.push_back(std::move(job));
    d->syncMaintenanceTimer();
    d->pumpPendingTrackThumbnails();
    return ++d->nextRequest;
}
Async::RequestId ExtensionHost::requestTrackArtworkBytes(
    const std::string &extensionId, const std::string &connectionId, const std::string &artworkRef,
    std::function<void(ExtensionArtwork::VerifiedBytes, std::string)> done,
    const std::string &sha256Hex,
    int targetTier,
    bool highPriority,
    const std::string &mediaItem)
{
    using namespace ExtensionArtwork;
    const auto fail = [this, &done](std::string code) -> Async::RequestId {
        if (done) {
            d->post([done = std::move(done), code = std::move(code)]() mutable {
                done({}, std::move(code));
            });
        }
        return 0;
    };
    if (!done) return 0;
    const std::string trimmedItem = muzaiten::native::trimUnicode(mediaItem);
    if (extensionId.empty() || (artworkRef.empty() && trimmedItem.empty())) {
        return fail(std::string("invalid_ref"));
    }
    if (d->shuttingDown) {
        return fail(std::string("extension_unavailable"));
    }
    auto *entry = d->find(extensionId);
    if (!entry || !entry->enabled || entry->blocked || entry->removing
        || !containsStr(entry->manifest.status.granted, ExtensionArtwork::capability)) {
        return fail(std::string("extension_unavailable"));
    }
    const auto current = serviceRouting()->connectionForAccountPin(extensionId, connectionId);
    if (!current) {
        return fail(std::string("stale_connection"));
    }
    ExtensionConnectionRef conn;
    if (entry->binding && entry->process && entry->process->running()) {
        conn = *entry->binding;
        ExtensionCatalogue::Session session{extensionId, entry->approval.fingerprint, entry->generation, conn};
        const std::string admissionErr = d->artworkSessionAdmission(session);
        const bool hasArtworkReadiness = std::ranges::any_of(entry->manifest.status.readiness,
            [&](const ExtensionReadiness &r) {
                return r.capability == ExtensionArtwork::capability
                    && (!r.connection || *r.connection == conn);
            });
        if (!admissionErr.empty() && admissionErr != std::string("extension_unavailable")
            && !(admissionErr == std::string("unavailable") && !hasArtworkReadiness)) {
            return fail(admissionErr);
        }
    } else {
        const auto *storedConn = d->currentConnection(*entry);
        const bool hasStoredConn = storedConn && storedConn->fingerprint == entry->manifest.fingerprint;
        if (!hasStoredConn || (!current->empty() && storedConn->status.ref.id != *current)) {
            return fail(std::string("extension_unavailable"));
        }
        if (!d->start(*entry, storedConn->status.ref)) {
            return fail(std::string("extension_unavailable"));
        }
        conn = storedConn->status.ref;
    }
    if (!current->empty() && conn.id != *current) {
        return fail(std::string("stale_connection"));
    }
    const int clampedSide = std::clamp(targetTier > 0 ? targetTier : 256, 256, 1200);
    const std::string key = muzaiten::native::dumpJson(Json::array({
        extensionId, conn.id, conn.generation, trimmedItem,
        artworkRef, sha256Hex, clampedSide,
    }));
    if (const auto activeIt = d->activeRawArtworkCallbacks.find(key); activeIt != d->activeRawArtworkCallbacks.end()) {
        const auto id = ++d->nextRequest;
        activeIt->second->push_back({id, std::move(done)});
        return id;
    }
    for (auto &queued : d->pendingTrackThumbs) {
        if (queued.rawBytesMode && queued.key == key) {
            const bool promote = highPriority && !queued.highPriority;
            if (promote) queued.highPriority = true;
            const auto id = ++d->nextRequest;
            queued.rawCallbacks.push_back({id, std::move(done)});
            if (promote) d->pumpPendingTrackThumbnails();
            return id;
        }
    }
    if (d->pendingTrackThumbs.size() >= 256) {
        return fail(std::string("resource_busy"));
    }
    const auto id = ++d->nextRequest;
    Impl::PendingTrackThumb job;
    job.key = key;
    job.extensionId = extensionId;
    job.connectionId = conn.id;
    job.artworkRef = artworkRef;
    job.mediaItem = trimmedItem;
    job.sha256Hex = sha256Hex;
    job.deadlineMs = now() + 20000;
    job.rawBytesMode = true;
    job.targetTier = clampedSide;
    job.highPriority = highPriority;
    job.rawCallbacks.push_back({id, std::move(done)});
    if (highPriority) {
        const auto firstBulk = std::ranges::find_if(d->pendingTrackThumbs, [](const auto &pending) {
            return !pending.highPriority;
        });
        d->pendingTrackThumbs.insert(firstBulk, std::move(job));
    } else {
        d->pendingTrackThumbs.push_back(std::move(job));
    }
    d->syncMaintenanceTimer();
    d->pumpPendingTrackThumbnails();
    return id;
}

bool ExtensionHost::canFetchTrackArtwork(const std::string &extensionId, const std::string &connectionId) const
{
    if (d->shuttingDown || extensionId.empty()) return false;
    const auto it = d->entries.find(extensionId);
    if (it == d->entries.end()) return false;
    const auto &entry = it->second;
    if (!entry.enabled || entry.blocked || entry.removing
        || !containsStr(entry.manifest.status.granted, ExtensionArtwork::capability)) {
        return false;
    }
    const auto current = serviceRouting()->connectionForAccountPin(extensionId, connectionId);
    if (!current) return false;
    if (entry.binding && entry.process && entry.process->running()) {
        if (!current->empty() && entry.binding->id != *current) return false;
        ExtensionCatalogue::Session session{extensionId, entry.approval.fingerprint, entry.generation, *entry.binding};
        const std::string admissionErr = d->artworkSessionAdmission(session);
        const bool hasArtworkReadiness = std::ranges::any_of(entry.manifest.status.readiness,
            [&](const ExtensionReadiness &r) {
                return r.capability == ExtensionArtwork::capability
                    && (!r.connection || *r.connection == *entry.binding);
            });
        return admissionErr.empty()
            || admissionErr == std::string("extension_unavailable")
            || (admissionErr == std::string("unavailable") && !hasArtworkReadiness);
    }
    const auto *storedConn = Impl::currentConnection(entry);
    const bool hasStoredConn = storedConn && storedConn->fingerprint == entry.manifest.fingerprint;
    if (!hasStoredConn || (!current->empty() && storedConn->status.ref.id != *current)) {
        return false;
    }
    return true;
}

std::optional<ExtensionArtworkDescriptor> ExtensionHost::activeAccountAvatar(const std::string &extensionId) const
{
    if (d->shuttingDown || extensionId.empty()) return std::nullopt;
    const auto it = d->entries.find(extensionId);
    if (it == d->entries.end() || !it->second.binding) return std::nullopt;
    return it->second.accountAvatar;
}

bool ExtensionHost::canFetchAccountAvatar(const std::string &extensionId, const std::string &connectionId,
                                          const std::string &artworkRef) const
{
    if (d->shuttingDown || extensionId.empty() || artworkRef.empty()) return false;
    const auto it = d->entries.find(extensionId);
    if (it == d->entries.end()) return false;
    const auto &entry = it->second;
    if (!entry.enabled || entry.blocked || entry.removing
        || !containsStr(entry.manifest.status.granted, ExtensionArtwork::capability)) {
        return false;
    }
    if (!entry.binding || !entry.process || !entry.process->running()) return false;
    if (!connectionId.empty() && entry.binding->id != connectionId) return false;
    if (!d->authorizedAccountAvatar(entry, artworkRef)) return false;
    ExtensionCatalogue::Session session{extensionId, entry.approval.fingerprint, entry.generation, *entry.binding};
    const std::string admissionErr = d->artworkSessionAdmission(session);
    const bool hasArtworkReadiness = std::ranges::any_of(entry.manifest.status.readiness,
        [&](const ExtensionReadiness &r) {
            return r.capability == ExtensionArtwork::capability
                && (!r.connection || *r.connection == *entry.binding);
        });
    return admissionErr.empty()
        || admissionErr == std::string("extension_unavailable")
        || (admissionErr == std::string("unavailable") && !hasArtworkReadiness);
}

Async::RequestId ExtensionHost::requestAccountAvatarBytes(
    const std::string &extensionId, const std::string &connectionId, const std::string &artworkRef,
    std::function<void(ExtensionArtwork::VerifiedBytes, std::string)> done,
    const std::string &sha256Hex, int targetTier, bool highPriority)
{
    using namespace ExtensionArtwork;
    const auto fail = [this, &done](std::string code) -> Async::RequestId {
        if (done) {
            d->post([done = std::move(done), code = std::move(code)]() mutable {
                done({}, std::move(code));
            });
        }
        return 0;
    };
    if (!done) return 0;
    if (extensionId.empty() || artworkRef.empty()) {
        return fail(std::string("invalid_ref"));
    }
    if (d->shuttingDown) {
        return fail(std::string("extension_unavailable"));
    }
    auto *entry = d->find(extensionId);
    if (!entry || !entry->enabled || entry->blocked || entry->removing
        || !containsStr(entry->manifest.status.granted, ExtensionArtwork::capability)) {
        return fail(std::string("extension_unavailable"));
    }
    if (!entry->binding || !entry->process || !entry->process->running()) {
        return fail(std::string("stale_connection"));
    }
    const ExtensionConnectionRef conn = *entry->binding;
    if (!connectionId.empty() && conn.id != connectionId) {
        return fail(std::string("stale_connection"));
    }
    const auto authorized = d->authorizedAccountAvatar(*entry, artworkRef);
    if (!authorized) {
        return fail(std::string("stale_connection"));
    }
    ExtensionCatalogue::Session session{extensionId, entry->approval.fingerprint, entry->generation, conn};
    const std::string admissionErr = d->artworkSessionAdmission(session);
    const bool hasArtworkReadiness = std::ranges::any_of(entry->manifest.status.readiness,
        [&](const ExtensionReadiness &r) {
            return r.capability == ExtensionArtwork::capability
                && (!r.connection || *r.connection == conn);
        });
    if (!admissionErr.empty() && admissionErr != std::string("extension_unavailable")
        && !(admissionErr == std::string("unavailable") && !hasArtworkReadiness)) {
        return fail(admissionErr);
    }
    const std::string effectiveSha = !sha256Hex.empty() ? sha256Hex : authorized->sha256Hex();
    const int clampedSide = std::clamp(targetTier > 0 ? targetTier : 128, 64, 512);
    const std::string key = muzaiten::native::dumpJson(Json::array({
        "account_avatar", extensionId, conn.id, conn.generation,
        artworkRef, effectiveSha, clampedSide,
    }));
    if (const auto activeIt = d->activeRawArtworkCallbacks.find(key); activeIt != d->activeRawArtworkCallbacks.end()) {
        const auto id = ++d->nextRequest;
        activeIt->second->push_back({id, std::move(done)});
        return id;
    }
    for (auto &queued : d->pendingTrackThumbs) {
        if (queued.rawBytesMode && queued.accountAvatarMode && queued.key == key) {
            const bool promote = highPriority && !queued.highPriority;
            if (promote) queued.highPriority = true;
            const auto id = ++d->nextRequest;
            queued.rawCallbacks.push_back({id, std::move(done)});
            if (promote) d->pumpPendingTrackThumbnails();
            return id;
        }
    }
    if (d->pendingTrackThumbs.size() >= 256) {
        return fail(std::string("resource_busy"));
    }
    const auto id = ++d->nextRequest;
    Impl::PendingTrackThumb job;
    job.key = key;
    job.extensionId = extensionId;
    job.connectionId = conn.id;
    job.artworkRef = artworkRef;
    job.sha256Hex = effectiveSha;
    job.deadlineMs = now() + 20000;
    job.rawBytesMode = true;
    job.accountAvatarMode = true;
    job.targetTier = clampedSide;
    job.highPriority = highPriority;
    job.rawCallbacks.push_back({id, std::move(done)});
    if (highPriority) {
        const auto firstBulk = std::ranges::find_if(d->pendingTrackThumbs, [](const auto &pending) {
            return !pending.highPriority;
        });
        d->pendingTrackThumbs.insert(firstBulk, std::move(job));
    } else {
        d->pendingTrackThumbs.push_back(std::move(job));
    }
    d->syncMaintenanceTimer();
    d->pumpPendingTrackThumbnails();
    return id;
}

ExtensionHost::ArtworkClearRequests ExtensionHost::clearArtworkBlobCaches()
{
    ArtworkClearRequests result;
    if (d->shuttingDown) return result;
    for (auto &[id, entry] : d->entries) {
        if (!entry.enabled || entry.removing
            || !containsStr(entry.manifest.status.granted, ExtensionArtwork::capability)) continue;
        if (!d->settings.setSetting(Impl::artworkClearKey(id), muzaiten::native::randomUuidV4())) {
            ++result.unavailable;
        } else if (d->dispatchArtworkClear(entry)) {
            ++result.sent;
        } else {
            ++result.deferred;
        }
    }
    return result;
}

bool ExtensionHost::cancelQueuedTrackArtworkBytes(Async::RequestId requestId)
{
    if (requestId == 0) return false;
    for (std::size_t i = 0; i < d->pendingTrackThumbs.size(); ++i) {
        auto &job = d->pendingTrackThumbs[i];
        if (!job.rawBytesMode) continue;
        for (std::size_t wi = 0; wi < job.rawCallbacks.size(); ++wi) {
            if (job.rawCallbacks.at(wi).id != requestId) continue;
            auto cb = std::move(job.rawCallbacks[wi].callback);
            job.rawCallbacks.erase(job.rawCallbacks.begin() + static_cast<std::ptrdiff_t>(wi));
            if (job.rawCallbacks.empty()) {
                d->pendingTrackThumbs.erase(d->pendingTrackThumbs.begin() + static_cast<std::ptrdiff_t>(i));
                d->syncMaintenanceTimer();
            }
            if (cb) {
                d->post([cb = std::move(cb)]() mutable {
                    cb({}, std::string("superseded"));
                });
            }
            return true;
        }
    }
    // Detach only this waiter. The provider may still finish the underlying request.
    for (auto it = d->activeRawArtworkCallbacks.begin(); it != d->activeRawArtworkCallbacks.end(); ++it) {
        auto &group = *it->second;
        const auto found = std::ranges::find(group, requestId, &Impl::RawArtworkWaiter::id);
        if (found == group.end()) continue;
        auto cb = std::move(found->callback);
        group.erase(found);
        if (group.empty()) d->activeRawArtworkCallbacks.erase(it);
        if (cb) d->post([cb = std::move(cb)]() mutable {
            cb({}, std::string("superseded"));
        });
        return true;
    }
    return false;
}
void ExtensionHost::closeCatalogue(CatalogueOwner &owner) { d->abandonCatalogue(&owner, std::string("canceled")); }
std::optional<ExtensionCatalogue::Session> ExtensionHost::readyTrackSession(
    const Track &track, const std::string &capability) const
{
    const auto media = MediaRef::fromUri(track.path);
    if (!media || !track.hasServiceSource() || track.missing) return {};
    const auto routing = serviceRouting();
    const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
    if (route.status != ServiceRouteResult::Status::Routed || route.extensionId != media->extensionId
        || route.uri != track.path)
        return {};
    const std::string routeExtQ = route.extensionId;
    const auto *entry = d->find(routeExtQ);
    if (!entry) return {};
    if (capability == std::string("radio")) {
        const auto approval = readApproval(d->settings.setting(approvalKey(routeExtQ)));
        if (!containsStr(grantFor(entry->manifest, approval), capability)
            || !containsStr(grantFor(entry->manifest, approval), "media.resolve")
            || !d->eligible(*entry) || !d->live(*entry, entry->generation))
            return {};
        if (const auto ready = d->explicitCapabilityReadiness(*entry, capability);
            ready && ready->state != ExtensionReadiness::State::Ready)
            return {};
        if (!containsStr(entry->manifest.status.granted, "connections")) {
            if (!route.connectionId.empty()) return {};
            return ExtensionCatalogue::Session{routeExtQ, approval.fingerprint, entry->generation, {}};
        }
    }
    if (!entry->binding || routing->artworkConnection(route) != entry->binding->id
        || !d->serviceAdmission(entry, *entry->binding, capability == std::string("radio") ? std::string("media.resolve") : capability).empty())
        return {};
    return ExtensionCatalogue::Session{routeExtQ, entry->approval.fingerprint, entry->generation, *entry->binding};
}

bool ExtensionHost::canStartTrackRadio(const Track &track) const
{
    if (readyTrackSession(track, std::string("radio")).has_value()) return true;
    const auto media = MediaRef::fromUri(track.path);
    if (!media || !track.hasServiceSource() || track.missing) return false;
    const auto routing = serviceRouting();
    const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
    if (route.status != ServiceRouteResult::Status::Routed || route.extensionId != media->extensionId
        || route.uri != track.path)
        return false;
    const std::string routeExtQ = route.extensionId;
    const auto *entry = d->find(routeExtQ);
    if (!entry || !d->backlogsLoaded || !d->eligible(*entry) || entry->removing || entry->opening
        || entry->reopenRejected)
        return false;
    // Allow radio availability when an enabled helper is merely idle-stopped;
    // if the helper is live and readyTrackSession missed, admission failed for a real reason.
    if (d->live(*entry, entry->generation)) return false;
    const auto approval = readApproval(d->settings.setting(approvalKey(routeExtQ)));
    const auto granted = grantFor(entry->manifest, approval);
    if (!containsStr(entry->manifest.status.granted, "radio")
        || !containsStr(entry->manifest.status.granted, "media.resolve")
        || !containsStr(granted, "radio")
        || !containsStr(granted, "media.resolve"))
        return false;
    if (const auto ready = d->explicitCapabilityReadiness(*entry, std::string("radio"));
        ready && ready->state != ExtensionReadiness::State::Ready)
        return false;
    if (const auto ready = d->explicitCapabilityReadiness(*entry, std::string("media.resolve"));
        ready && ready->state != ExtensionReadiness::State::Ready)
        return false;
    if (!containsStr(entry->manifest.status.granted, "connections")) {
        return route.connectionId.empty();
    }
    const auto *storedConn = d->currentConnection(*entry);
    if (!storedConn || storedConn->removed || storedConn->status.retired
        || storedConn->fingerprint != approval.fingerprint)
        return false;
    return routing->artworkConnection(route) == storedConn->status.ref.id;
}

std::string ExtensionHost::declaredEntityDestination(const ExtensionCatalogue::Session &session,
                                                 const ExtensionCatalogue::Detail &detail) const
{
    const auto *entry = d->find(session.extension);
    if (!entry || entry->manifest.status.destinations.empty()
        || !ExtensionCatalogue::Wire::encode(detail, session.connection))
        return {};
    using ExtensionCatalogue::SubjectKind;
    std::string_view subject;
    switch (detail.kind) {
    case SubjectKind::Artist: subject = "artist"; break;
    case SubjectKind::Release: subject = "release"; break;
    default: return {};
    }
    const auto item = entry->manifest.status.serviceItemFor(subject);
    if (!item || item->service != detail.ref.service || item->item != detail.ref.item) return {};
    return entry->manifest.status.destinations.front().id;
}

void ExtensionHost::openCatalogueDetailRoute(std::string route, std::uint64_t serial, const ExtensionCatalogue::Session &session,
                                             std::string destination, ExtensionCatalogue::Detail detail)
{
    d->openCatalogueRoute(route, serial, session.extension, std::move(destination), session, std::move(detail));
}

void ExtensionHost::openCatalogueRoute(std::string route, std::uint64_t serial, std::string extension, std::string destination)
{
    d->openCatalogueRoute(route, serial, std::move(extension), std::move(destination));
}
bool ExtensionHost::hasCatalogueRoute(std::string route) const
{
    return d->catalogueRoutes.contains(route);
}
void ExtensionHost::queryCatalogueRoute(std::string route, std::uint64_t serial, ExtensionCatalogue::Query query,
                                        const std::string &accountPin)
{
    d->queryCatalogueRoute(route, serial, std::move(query), accountPin);
}
ExtensionCatalogue::PrepareObservation
ExtensionHost::prepareCatalogueObservation(const ExtensionCatalogue::ObservationSelection &selection)
{
    assert(std::this_thread::get_id() == d->ownerThread);
    using namespace ExtensionCatalogue;
    using muzaiten::musicdata::RecordKind;
    const auto route = mapValue(d->catalogueRoutes, selection.route);
    if (!route) return std::unexpected(ObservationError{ObservationError::StaleSelection});
    const auto item = d->selectedCatalogueItem(*route, selection);
    if (!item) return std::unexpected(item.error());
    if ((*item)->isBatchWrapper()) return std::unexpected(ObservationError{ObservationError::BrowseOnly});

    const auto *entry = d->find(route->session->extension);
    if (!entry) return std::unexpected(ObservationError{ObservationError::StaleSelection});

    const auto routing = serviceRouting();
    if (!routing->observationOwnersReady())
        return std::unexpected(ObservationError{ObservationError::MissingTrackOwnership});
    const std::string routeExtStd = route->session->extension;
    const auto ext = routing->extension(routeExtStd);
    const bool allowLegacyMediaReuse = !ext || !ext->hasAccountConnections() || ext->eligibleAccounts().size() <= 1;

    RecordKind recordKind = RecordKind::Recording;
    switch ((*item)->kind) {
    case SubjectKind::Artist: recordKind = RecordKind::Artist; break;
    case SubjectKind::Work: recordKind = RecordKind::Work; break;
    case SubjectKind::ReleaseGroup: recordKind = RecordKind::ReleaseGroup; break;
    case SubjectKind::Release: recordKind = RecordKind::Release; break;
    case SubjectKind::Recording:
    case SubjectKind::Track: recordKind = RecordKind::Recording; break;
    case SubjectKind::Playlist:
    case SubjectKind::Genre:
    case SubjectKind::Link:
        return std::unexpected(ObservationError{ObservationError::BrowseOnly});
    }

    const std::vector<std::string> &declaredServices = entry->manifest.status.services;
    const bool publicSubject = routing
        && effectiveExtensionScope(*routing, routeExtStd, (*item)->source.reportedScope,
                                   (*item)->source.ref) == ObservationScope::Public
        && isPublicCatalogueSubject(declaredServices, **item);
    const ObservationScope subjectScope = publicSubject
        ? ObservationScope::Public
        : ObservationScope::Account;
    const bool hasListing = (*item)->listing.has_value();
    std::optional<ObservationScope> listingScope;
    if (hasListing) {
        const bool publicListing = publicSubject
            && effectiveExtensionScope(*routing, routeExtStd, (*item)->source.reportedScope,
                                       (*item)->source.ref, (*item)->listing->source.ref.service)
                == ObservationScope::Public
            && isPublicCatalogueListing(declaredServices, **item);
        listingScope = publicListing
            ? ObservationScope::Public
            : ObservationScope::Account;
    }

    std::string ownerAccount = route->session->connection.id;
    if (ownerAccount.empty() && ext && !ext->hasAccountConnections())
        ownerAccount = std::string(extensionOwnerAccountToken);
    const bool needsAccountOwner = subjectScope == ObservationScope::Account
        || (listingScope && *listingScope == ObservationScope::Account);
    if (needsAccountOwner && ownerAccount.empty())
        return std::unexpected(ObservationError{ObservationError::StaleSelection});

    PreparedObservation::Spec spec;
    spec.subjectScope = subjectScope;
    spec.listingScope = listingScope;
    spec.declaredServices = declaredServices;
    spec.extension = route->session->extension;
    spec.account = ownerAccount;
    spec.subjectRef = (*item)->source.ref;
    spec.item = **item;
    spec.subjectRecordKind = recordKind;
    spec.allowLegacyMediaReuse = allowLegacyMediaReuse
        && subjectScope == ObservationScope::Account
        && recordKind == RecordKind::Recording;
    if (hasListing) {
        spec.listingRef = (*item)->listing->source.ref;
        if (listingScope == ObservationScope::Public)
            spec.listingIdentifiers = (*item)->listing->identifiers;
        spec.emitListingOf = (recordKind == RecordKind::Recording);
    }
    return PreparedObservation(std::move(spec));
}
std::expected<muzaiten::domain::AdmitObservation, std::string>
ExtensionHost::prepareExtensionTrackObservation(const Track &track) const
{
    using namespace ExtensionCatalogue;
    const auto ref = MediaRef::fromUri(track.path);
    if (!ref || ref->extensionId.empty() || ref->item.empty())
        return std::unexpected(std::string("Track is not a valid extension media item"));
    if (track.extensionConnectionId == extensionOwnerAccountToken)
        return std::unexpected(std::string("Invalid extension account pin"));

    const auto routing = serviceRouting();
    if (!routing->observationOwnersReady())
        return std::unexpected(std::string("Extension account storage is not ready"));
    const auto ext = routing->extension(ref->extensionId);
    const auto refs = routing->derivePlaybackRefs(ref->extensionId, ref->item);
    const Impl::Entry *hostEntry = d->find(ref->extensionId);
    const Impl::Entry::CheckedPublicProvenance *checkedProv = nullptr;
    if (hostEntry) {
        const ExtensionTrackOwnerKey pubKey{
            ref->toUri(), ObservationScope::Public, ref->extensionId, {}};
        if (const auto provIt = hostEntry->publicProvenance.find(pubKey);
            provIt != hostEntry->publicProvenance.end()) {
            checkedProv = &provIt->second;
        }
    }

    const bool registeredCoords = effectiveExtensionScope(
        *routing, ref->extensionId, ReportedScope::Public, refs.subjectRef, refs.listingRef.service)
        == ObservationScope::Public;

    // Validate any carried account pin before deciding public vs account scope so stale
    // or unexpected pins are always refused cleanly.
    if (!track.extensionConnectionId.empty()) {
        if (!ext || !ext->hasAccountConnections())
            return std::unexpected(std::string("Unexpected account pin on connectionless extension"));
        const auto active = routing->connectionForAccountPin(ref->extensionId, track.extensionConnectionId);
        if (!active || active->empty())
            return std::unexpected(std::string("Track account pin does not match the active account"));
    }

    const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
    const auto owner = extensionTrackOwnerKey(track, routing.get(), &route);
    const bool explicitPublicListing = owner && owner->isPublic()
        && track.extensionListing && !track.extensionListing->accountScoped;
    const auto subjectProfile = muzaiten::musicdata::registeredServiceItem(
        refs.subjectRef.service, refs.subjectRef.item);
    const bool playableSubjectRegistered = subjectProfile
        && (subjectProfile->subject == "listing" || subjectProfile->subject == "recording" || subjectProfile->subject == "track");
    const auto matchesCheckedListing = [&]() {
        if (!checkedProv || !explicitPublicListing) return false;
        if (checkedProv->subjectRef != refs.subjectRef || checkedProv->listingRef != refs.listingRef) return false;
        if (track.extensionListing->key != checkedProv->listingRef.key) return false;
        if (track.extensionListing->service == checkedProv->listingRef.service) return true;
        if (track.extensionListing->service == checkedProv->subjectRef.service) {
            const std::string subjectId = checkedProv->subjectRef.service + "/"
                + checkedProv->subjectRef.item + ":" + checkedProv->subjectRef.key;
            const auto normSubject = muzaiten::musicdata::normalizeIdentifier(subjectId, false);
            if (normSubject) {
                for (const std::string &raw : checkedProv->listingIdentifiers) {
                    if (const auto norm = muzaiten::musicdata::normalizeIdentifier(raw, false);
                        norm && *norm == *normSubject) {
                        return true;
                    }
                }
            }
        }
        return false;
    };
    const bool provedByCatalogue = registeredCoords && playableSubjectRegistered && explicitPublicListing
        && track.extensionConnectionId.empty()
        && matchesCheckedListing();
    const bool provedByDirectRegisteredTuple = registeredCoords && playableSubjectRegistered && explicitPublicListing
        && track.extensionConnectionId.empty()
        && track.extensionListing && !track.extensionListing->accountScoped
        && track.extensionListing->service == refs.subjectRef.service
        && track.extensionListing->service == refs.listingRef.service
        && track.extensionListing->key == ref->item;
    const bool publicProved = provedByCatalogue || provedByDirectRegisteredTuple;

    ObservationScope scope = ObservationScope::Account;
    std::string account;
    if (publicProved) {
        scope = ObservationScope::Public;
    } else if (ext && ext->hasAccountConnections()) {
        std::optional<ExtensionTrackOwnerKey> acctOwner = owner;
        if (!acctOwner || acctOwner->isPublic()) {
            Track unproved = track;
            unproved.extensionListing.reset();
            acctOwner = extensionTrackOwnerKey(unproved, routing.get());
        }
        if (!acctOwner || acctOwner->isPublic() || acctOwner->account.empty())
            return std::unexpected(std::string("Extension account is not connected"));
        if (acctOwner->account == "media" || acctOwner->account == extensionOwnerAccountToken) {
            if (ext->activeConnectionId.empty())
                return std::unexpected(std::string("Extension account is not connected"));
            if (ext->eligibleAccounts().size() > 1)
                return std::unexpected(std::string("Choose an account to observe this item"));
            account = ext->activeConnectionId;
        } else {
            const auto active = routing->connectionForAccountPin(ref->extensionId, acctOwner->account);
            if (!active || active->empty())
                return std::unexpected(std::string("Track account pin does not match the active account"));
            account = *active;
        }
    } else {
        account = (owner && !owner->isPublic() && !owner->account.empty() && owner->account != "media")
            ? owner->account
            : std::string(extensionOwnerAccountToken);
    }

    Item item;
    item.kind = SubjectKind::Recording;
    item.source.ref = refs.subjectRef;
    item.source.reportedScope = scope == ObservationScope::Public ? ReportedScope::Public : ReportedScope::Account;
    Listing listing;
    listing.source = Source{refs.listingRef, item.source.reportedScope};
    listing.playable = Playability::Playable;
    item.listing = std::move(listing);

    if (provedByCatalogue) {
        // Public catalogue evidence takes every field exclusively from the checked public
        // catalogue source so unproved or account-scoped playback fields never leak publicly.
        item.fields = checkedProv->fields;
        item.supplier = checkedProv->supplier;
        item.listing->form = checkedProv->listingForm;
        item.listing->quality = checkedProv->listingQuality;
        item.listing->identifiers = checkedProv->listingIdentifiers;
    } else {
        Track::PersistedDisplayFields display;
        if (scope == ObservationScope::Public) {
            // Public evidence (including direct-registered-tuple admission) takes title and
            // duration strictly from held public metadata via the Shared helper.
            display = sharedExtensionDisplay(track);
        } else if (track.isPublicExtensionListing()) {
            std::unordered_set<std::string> allowedConnections;
            if (!account.empty() && account != extensionOwnerAccountToken)
                allowedConnections.insert(account);
            if (ext && ext->activeConnectionId == account) {
                if (!ext->activeAccountId.empty()) allowedConnections.insert(ext->activeAccountId);
                for (const std::string &cid : ext->activeAccountConnectionIds) {
                    if (!cid.empty()) allowedConnections.insert(cid);
                }
            }
            std::optional<muzaiten::domain::CoreStore> core;
            if (d->hasCatalogueOwner()) {
                if (auto opened = muzaiten::domain::CoreStore::open(d->catalogueOwner->ratingCorePath()))
                    core.emplace(std::move(*opened));
            }
            display = extensionFacingDisplayFields(
                track, ref->extensionId, account, allowedConnections,
                core ? &*core : nullptr, routing.get(), d->makePublicCacheLookup(routing));
        } else {
            display = track.persistedDisplayFields(Track::Destination::Private);
        }
        const std::string title = plainText(display.title);
        item.fields.title = title.empty() ? ref->item : title;
        if (display.durationMs > 0) item.fields.durationMs = static_cast<std::uint64_t>(display.durationMs);

        const std::string artist = plainText(display.artistName);
        if (!artist.empty()) {
            Credit credit;
            credit.name = artist;
            const std::string artistKey = muzaiten::native::trimUnicode(track.extensionArtistKey);
            if (!artistKey.empty() && !artistKey.starts_with("name-")) {
                const auto artistServiceItem = ext ? ext->serviceItemFor("artist") : std::nullopt;
                if (scope == ObservationScope::Public) {
                    if (artistServiceItem) {
                        const Reference artistRef{artistServiceItem->service, artistServiceItem->item, artistKey};
                        if (effectiveExtensionScope(*routing, ref->extensionId, ReportedScope::Public, artistRef)
                            == ObservationScope::Public) {
                            credit.artist = Source{artistRef, ReportedScope::Public};
                        }
                    }
                } else if (artistServiceItem && !artistServiceItem->service.empty() && !artistServiceItem->item.empty()) {
                    credit.artist = Source{{artistServiceItem->service, artistServiceItem->item, artistKey},
                                           ReportedScope::Account};
                }
            }
            item.fields.credits = std::vector<Credit>{std::move(credit)};
        }

        const std::string date = muzaiten::native::trimUnicode(track.date);
        if (!date.empty()) {
            const auto isDigit = [](char c) noexcept { return c >= '0' && c <= '9'; };
            bool matchesIso = (date.size() == 4 || date.size() == 7 || date.size() == 10);
            for (std::size_t i = 0; matchesIso && i < 4; ++i) matchesIso = isDigit(date[i]);
            if (matchesIso && date.size() >= 7) {
                matchesIso = date[4] == '-' && isDigit(date[5]) && isDigit(date[6]);
            }
            if (matchesIso && date.size() == 10) {
                matchesIso = date[7] == '-' && isDigit(date[8]) && isDigit(date[9]);
            }
            if (matchesIso) {
                const int year = std::stoi(date.substr(0, 4));
                const int month = date.size() >= 7 ? std::stoi(date.substr(5, 2)) : 1;
                const int day = date.size() == 10 ? std::stoi(date.substr(8, 2)) : 1;
                const std::chrono::year_month_day ymd{
                    std::chrono::year{year},
                    std::chrono::month{static_cast<unsigned>(month)},
                    std::chrono::day{static_cast<unsigned>(day)},
                };
                if (month >= 1 && month <= 12 && day >= 1 && day <= 31 && ymd.ok())
                    item.fields.released = date;
            }
        }

        std::set<std::string> sortedIds;
        const std::string rawIsrc = muzaiten::native::trimUnicode(track.isrc);
        if (!rawIsrc.empty() && rawIsrc.size() <= 32 && rawIsrc.find("://") == std::string::npos) {
            const bool hasPrefix = rawIsrc.size() >= 5
                && muzaiten::native::equalsIgnoreCaseAscii(std::string_view(rawIsrc).substr(0, 5), "isrc:");
            const std::string candidate = hasPrefix ? rawIsrc : ("isrc:" + rawIsrc);
            if (const auto normalized = muzaiten::musicdata::normalizeIdentifier(candidate, false);
                normalized && normalized->starts_with("isrc:")) {
                sortedIds.insert(*normalized);
            }
        }
        if (!sortedIds.empty()) {
            std::vector<std::string> ids;
            ids.reserve(sortedIds.size());
            for (const std::string &id : sortedIds) ids.push_back(id);
            item.fields.identifiers = std::move(ids);
        }
    }

    PreparedObservation::Spec spec;
    spec.subjectScope = scope;
    spec.listingScope = scope;
    if (ext) {
        for (const std::string &svc : ext->services)
            spec.declaredServices.push_back(svc);
    }
    spec.extension = ref->extensionId;
    spec.account = account;
    spec.subjectRef = refs.subjectRef;
    spec.listingRef = refs.listingRef;
    spec.item = std::move(item);
    spec.subjectRecordKind = muzaiten::musicdata::RecordKind::Recording;
    spec.emitListingOf = true;
    spec.allowLegacyMediaReuse = (scope == ObservationScope::Account)
        && (!ext || !ext->hasAccountConnections() || ext->eligibleAccounts().size() <= 1);
    if (provedByCatalogue) spec.listingIdentifiers = checkedProv->listingIdentifiers;

    return muzaiten::domain::AdmitObservation(std::shared_ptr<PreparedObservation>(
        new PreparedObservation(std::move(spec))));
}
void ExtensionHost::bindCatalogueOwner(muzaiten::domain::DomainCoordinator &owner)
{
    assert(std::this_thread::get_id() == d->ownerThread);
    assert(!d->hasCatalogueOwner());
    d->catalogueOwner = &owner;
    d->catalogueOwnerAlive = owner.aliveToken();
}
void ExtensionHost::admitCatalogue(ExtensionCatalogue::AdmissionRequest request, ExtensionCatalogue::AdmissionReply reply)
{
    assert(std::this_thread::get_id() == d->ownerThread);
    using namespace ExtensionCatalogue;
    using namespace muzaiten::domain;
    if (!d->hasCatalogueOwner() || d->shuttingDown) {
        reply(std::unexpected(CoreError{CoreErrorCode::Unopened, "Catalogue admission is unavailable"}));
        return;
    }
    if (request.id.empty()) {
        reply(std::unexpected(CoreError{CoreErrorCode::Rejected, "Missing catalogue admission ID"}));
        return;
    }
    auto checked = prepareCatalogueObservation(request.selection);
    if (!checked) {
        const auto code = checked.error().code;
        const bool stale = code == ObservationError::StaleSelection || code == ObservationError::SubjectMismatch;
        reply(std::unexpected(CoreError{stale ? CoreErrorCode::StaleRevision : CoreErrorCode::Rejected,
            stale ? "Catalogue selection is stale" : "Catalogue selection cannot be admitted"}));
        return;
    }
    const auto submitted = d->catalogueOwner->submit(d->alive.token(), CoreCommand{
        request.id,
        AdmitObservation{std::make_shared<PreparedObservation>(std::move(*checked))}, {}}, reply);
    if (!submitted) reply(std::unexpected(submitted.error()));
}
std::optional<ExtensionCatalogue::CheckedAction>
ExtensionHost::checkedCatalogueAction(const ExtensionCatalogue::ActionSelection &selection)
{
    using namespace ExtensionCatalogue;
    using enum Component::Action;
    const auto route = mapValue(d->catalogueRoutes, selection.route);
    if (!route || !route->session || *route->session != selection.session || !selection.serial
        || selection.detail != (route->detailSerial != 0)
        || (selection.detail ? route->detailSerial : route->pageSerial) != selection.serial) return {};
    const auto &checked = selection.detail ? route->detail : route->page;
    auto *entry = d->find(selection.session.extension);
    if (!checked || !d->serviceAdmission(entry, selection.session.connection, capability).empty()
        || entry->generation != selection.session.processGeneration
        || entry->approval.fingerprint != selection.session.fingerprint) return {};

    const auto find = [&](const auto &self, const std::vector<Component> &components) -> const Component * {
        for (const auto &component : components) {
            if (component.kind == Component::Kind::Action && component.actionIndex == selection.index) return &component;
            if (const auto *child = self(self, component.children)) return child;
        }
        return nullptr;
    };
    const auto *component = find(find, checked->presentation.components);
    if (!component || component->action == Unavailable || component->action == Search
        || component->action == OpenDestination) return {};
    Item subject;
    if (component->actionRow >= 0) {
        const Item *item = std::get_if<Item>(&checked->content);
        if (const auto *page = std::get_if<Page>(&checked->content);
            page && static_cast<std::size_t>(component->actionRow) < page->items.size())
            item = &page->items.at(static_cast<std::size_t>(component->actionRow));
        if (!item || item->source.ref != selection.subject) return {};
        subject = *item;
    } else if (selection.subject != Reference{}) {
        return {};
    }

    const auto granted = [&](const std::string &name) {
        const auto approval = readApproval(d->settings.setting(approvalKey(selection.session.extension)));
        return containsStr(entry->manifest.status.granted, name) && containsStr(grantFor(entry->manifest, approval), name);
    };
    std::optional<CatalogueInvocation> invoke;
    if (component->action == Invoke) {
        const auto &actions = entry->manifest.status.actions;
        const auto declared = std::ranges::find(actions, component->target, &ExtensionAction::id);
        if (declared == actions.end() || !declared->catalogue || !granted(std::string("actions"))) return {};
        invoke = declared->catalogue;
    }
    const bool directQueue = component->action == Enqueue || component->action == PlayNow || component->action == PlayNext;
    const bool invokeQueue = invoke && invoke->outcome != std::string("message");
    if (directQueue && (!granted(std::string("media.resolve")) || component->actionRow < 0 || !subject.isDeliverable()))
        return {};
    if (invokeQueue && (!granted(std::string("media.resolve")) || component->actionRow < 0))
        return {};
    return CheckedAction{*component, std::move(subject), std::move(invoke)};
}



void ExtensionHost::invokeCatalogueAction(ExtensionCatalogue::ActionSelection selection, Json input,
    ExtensionCatalogue::ActionReply reply)
{
    const auto checked = checkedCatalogueAction(selection);
    if (!checked || !checked->invocation || !ExtensionCatalogue::Wire::validActionInput(*checked->invocation, input))
        return reply(Json{{"error", "Catalogue action or input is unavailable."}});
    const auto &ref = selection.subject;
    Json binding = {{"action", checked->component.target},
                    {"route_serial", static_cast<std::int64_t>(selection.serial)}};
    if (!ref.key.empty()) {
        binding["subject"] = Json{{"service", ref.service},
                                  {"item", ref.item},
                                  {"key", ref.key}};
    }
    auto params = selection.session.connection.toJson();
    for (auto it = binding.begin(); it != binding.end(); ++it) params[it.key()] = it.value();
    params["input"] = std::move(input);
    params["outcome"] = checked->invocation->outcome;
    const bool singlePlayable = checked->item.isDeliverable();
    d->request(selection.session.extension, std::string("actions.invoke"), params,
        [this, selection, binding, expected = checked->invocation->outcome, singlePlayable, reply](Async::Result<Json> result) {
            if (!result.ok()) {
                const bool authError = result.error.code == std::string("needs_sign_in") || result.error.code == std::string("auth_expired");
                if (authError && d->sameCatalogueActionContext(selection.route, selection.session, selection.serial, selection.detail))
                    return reply(Json{{"error", "Sign-in required. Open Accounts and activity to connect or sign in."}});
                if (!checkedCatalogueAction(selection))
                    return reply(Json{{"error", "Catalogue action is stale or unavailable."}});
                return reply(Json{{"error", "Catalogue action did not complete."}});
            }
            if (!checkedCatalogueAction(selection))
                return reply(Json{{"error", "Catalogue action is stale or unavailable."}});
            const auto &response = *result.value;
            const Json *respBinding = muzaiten::native::findField(response, "binding");
            if (!respBinding || *respBinding != binding || muzaiten::native::getString(response, "kind") != expected)
                return reply(Json{{"error", "Extension returned a mismatched catalogue action outcome."}});
            if (expected == std::string("message")) {
                const Json *message = muzaiten::native::findField(response, "text");
                if (!message || !message->is_string() || message->get_ref<const std::string &>().size() > 1024 || response.size() != 5)
                    return reply(Json{{"error", "Extension returned an invalid catalogue action message."}});
                return reply(Json{{"message", plainText(message->get_ref<const std::string &>())}});
            }
            if (const Json *rawItems = muzaiten::native::findField(response, "items")) {
                const Json *nextVal = muzaiten::native::findField(response, "next");
                const Json *dynamicVal = muzaiten::native::findField(response, "is_dynamic");
                const Json *kind = muzaiten::native::findField(response, "collection_kind");
                const size_t expectedSize = 5u + (nextVal != nullptr) + (dynamicVal != nullptr) + (kind != nullptr);
                if (!validCollectionKind(kind) || response.size() != expectedSize || !rawItems->is_array()
                    || rawItems->empty() || rawItems->size() > 5000
                    || !validQueueCursor(nextVal)
                    || (dynamicVal && !dynamicVal->is_boolean()))
                    return reply(Json{{"error", "Extension returned an invalid catalogue queue outcome."}});
                for (const auto &entry : *rawItems) {
                    Track parsed;
                    if (!entry.is_object() || !parseExtensionTrackObject(selection.session.extension, entry, parsed))
                        return reply(Json{{"error", "Extension returned an invalid catalogue queue outcome."}});
                }
                Json out = {{"queue", expected}, {"items", *rawItems}};
                appendCollectionKind(out, response);
                if (nextVal && !nextVal->is_null()) out["next"] = *nextVal;
                if (dynamicVal) out["is_dynamic"] = dynamicVal->get<bool>();
                return reply(std::move(out));
            }
            if (response.size() != 4 || !singlePlayable)
                return reply(Json{{"error", "Extension returned an invalid catalogue queue outcome."}});
            reply(Json{{"queue", expected}});
        });
}

std::optional<std::vector<ExtensionCatalogue::Item>>
ExtensionHost::resolveDirectCatalogueItems(const ExtensionCatalogue::DirectActionSelection &selection)
{
    using namespace ExtensionCatalogue;
    const auto route = mapValue(d->catalogueRoutes, selection.route);
    if (!route || !route->session || *route->session != selection.session || !selection.serial
        || selection.detail != (route->detailSerial != 0)
        || (selection.detail ? route->detailSerial : route->pageSerial) != selection.serial
        || selection.items.empty()) return {};
    const auto &checked = selection.detail ? route->detail : route->page;
    auto *entry = d->find(selection.session.extension);
    if (!checked || !d->serviceAdmission(entry, selection.session.connection, capability).empty()
        || entry->generation != selection.session.processGeneration
        || entry->approval.fingerprint != selection.session.fingerprint) return {};

    const auto approval = readApproval(d->settings.setting(approvalKey(selection.session.extension)));
    const auto liveGrants = grantFor(entry->manifest, approval);
    // Only an action that queues music needs the media grant. The built-in
    // queue commands always do, whatever an extension calls its own actions.
    const bool queues = selection.action == "play_now" || selection.action == "play_next" || selection.action == "enqueue";
    const bool message = !queues && std::ranges::any_of(entry->manifest.status.actions, [&](const ExtensionAction &action) {
        return action.id == selection.action && action.catalogue && action.catalogue->outcome == "message";
    });
    if (!message
        && (!containsStr(entry->manifest.status.granted, "media.resolve") || !containsStr(liveGrants, "media.resolve")))
        return {};

    const auto matchesSelected = [](const Item &it, const DirectActionItem &selectedItem) {
        if (it.source.ref != selectedItem.subject) return false;
        if (!selectedItem.verifyListing) return true;
        if (it.occurrenceKey != selectedItem.occurrenceKey) return false;
        if (!selectedItem.listing) return !it.listing.has_value();
        return it.listing.has_value()
            && it.listing->source == selectedItem.listing->source
            && it.listing->identifiers == selectedItem.listing->identifiers;
    };

    const auto resolveEntry = [&](const DirectActionItem &selectedItem) -> const Item * {
        if (!selection.detail) {
            const auto *page = std::get_if<Page>(&checked->content);
            if (!page || !selectedItem.row
                || *selectedItem.row >= page->items.size())
                return nullptr;
            const auto &it = page->items.at(*selectedItem.row);
            return matchesSelected(it, selectedItem) ? &it : nullptr;
        }
        if (!selectedItem.row) {
            const auto *rootItem = std::get_if<Item>(&checked->content);
            return (rootItem && matchesSelected(*rootItem, selectedItem)) ? rootItem : nullptr;
        }
        if (*selectedItem.row >= checked->detailItems.size())
            return nullptr;
        const auto &child = checked->detailItems.at(*selectedItem.row);
        return matchesSelected(child, selectedItem) ? &child : nullptr;
    };

    std::vector<Item> items;
    items.reserve(selection.items.size());
    for (const auto &selected : selection.items) {
        const auto *found = resolveEntry(selected);
        if (!found) return {};
        items.push_back(*found);
    }
    return items;
}

void ExtensionHost::invokeDirectCatalogueAction(ExtensionCatalogue::DirectActionSelection selection,
                                                ExtensionCatalogue::ActionReply reply)
{
    using namespace ExtensionCatalogue;
    if (selection.items.size() != 1)
        return reply(Json{{"error", "Select one item for this catalogue action."}});
    const auto items = resolveDirectCatalogueItems(selection);
    auto *entry = d->find(selection.session.extension);
    if (!items || items->empty() || !entry)
        return reply(Json{{"error", "Catalogue item is stale or unavailable."}});
    const auto approval = readApproval(d->settings.setting(approvalKey(selection.session.extension)));
    const auto liveGrants = grantFor(entry->manifest, approval);
    if (!containsStr(entry->manifest.status.granted, "actions") || !containsStr(liveGrants, "actions"))
        return reply(Json{{"error", "Extension action capability is not granted."}});
    const auto &actions = entry->manifest.status.actions;
    const auto declared = std::ranges::find(actions, selection.action, &ExtensionAction::id);
    if (declared == actions.end() || !declared->catalogue)
        return reply(Json{{"error", "Catalogue action is unavailable."}});

    const auto &ref = selection.items.front().subject;
    const auto &subjectItem = items->front();
    Json binding = {{"action", declared->id},
                    {"route_serial", static_cast<std::int64_t>(selection.serial)},
                    {"subject", Json{{"service", ref.service},
                                     {"item", ref.item},
                                     {"key", ref.key}}}};
    auto params = selection.session.connection.toJson();
    for (auto it = binding.begin(); it != binding.end(); ++it) params[it.key()] = it.value();
    params["input"] = Json::object();
    params["outcome"] = declared->catalogue->outcome;
    const bool singlePlayable = subjectItem.isDeliverable();
    d->request(selection.session.extension, std::string("actions.invoke"), params,
        [this, selection, binding, expected = declared->catalogue->outcome, singlePlayable, reply](Async::Result<Json> result) {
            if (!result.ok()) {
                const bool authError = result.error.code == std::string("needs_sign_in") || result.error.code == std::string("auth_expired");
                if (authError && d->sameCatalogueActionContext(selection.route, selection.session, selection.serial, selection.detail))
                    return reply(Json{{"error", "Sign-in required. Open Accounts and activity to connect or sign in."}});
                if (!resolveDirectCatalogueItems(selection))
                    return reply(Json{{"error", "Catalogue action is stale or unavailable."}});
                return reply(Json{{"error", "Catalogue action did not complete."}});
            }
            if (!resolveDirectCatalogueItems(selection))
                return reply(Json{{"error", "Catalogue action is stale or unavailable."}});
            const auto &response = *result.value;
            const Json *respBinding = muzaiten::native::findField(response, "binding");
            if (!respBinding || *respBinding != binding || muzaiten::native::getString(response, "kind") != expected)
                return reply(Json{{"error", "Extension returned a mismatched catalogue action outcome."}});
            if (expected == std::string("message")) {
                const Json *message = muzaiten::native::findField(response, "text");
                if (!message || !message->is_string() || message->get_ref<const std::string &>().size() > 1024 || response.size() != 5)
                    return reply(Json{{"error", "Extension returned an invalid catalogue action message."}});
                return reply(Json{{"message", plainText(message->get_ref<const std::string &>())}});
            }
            if (const Json *rawItems = muzaiten::native::findField(response, "items")) {
                const Json *nextVal = muzaiten::native::findField(response, "next");
                const Json *dynamicVal = muzaiten::native::findField(response, "is_dynamic");
                const Json *kind = muzaiten::native::findField(response, "collection_kind");
                const size_t expectedSize = 5u + (nextVal != nullptr) + (dynamicVal != nullptr) + (kind != nullptr);
                if (!validCollectionKind(kind) || response.size() != expectedSize || !rawItems->is_array()
                    || rawItems->empty() || rawItems->size() > 5000
                    || !validQueueCursor(nextVal)
                    || (dynamicVal && !dynamicVal->is_boolean()))
                    return reply(Json{{"error", "Extension returned an invalid catalogue queue outcome."}});
                for (const auto &entryObj : *rawItems) {
                    Track parsed;
                    if (!entryObj.is_object() || !parseExtensionTrackObject(selection.session.extension, entryObj, parsed))
                        return reply(Json{{"error", "Extension returned an invalid catalogue queue outcome."}});
                }
                Json out = {{"queue", expected}, {"items", *rawItems}};
                appendCollectionKind(out, response);
                if (nextVal && !nextVal->is_null()) out["next"] = *nextVal;
                if (dynamicVal) out["is_dynamic"] = dynamicVal->get<bool>();
                return reply(std::move(out));
            }
            if (response.size() != 4 || !singlePlayable)
                return reply(Json{{"error", "Extension returned an invalid catalogue queue outcome."}});
            reply(Json{{"queue", expected}});
        });
}

void ExtensionHost::closeCatalogueDetail(std::string route)
{
    if (const auto active = mapValue(d->catalogueRoutes, route)) d->closeCatalogueDetail(*active);
}
void ExtensionHost::requestCatalogueArtwork(ExtensionArtwork::RouteRequest request)
{
    d->requestCatalogueArtwork(std::move(request));
}
void ExtensionHost::closeCatalogueRoute(std::string route) { d->closeCatalogueRoute(route); }
ExtensionCatalogue::Cursor ExtensionHost::forkCatalogueCursor(CatalogueOwner &newOwner, std::string fromRoute, bool detail,
                                                              ExtensionCatalogue::Cursor cursor)
{
    using namespace ExtensionCatalogue;
    assert(std::this_thread::get_id() == d->ownerThread);
    if (cursor.empty()) return {};
    const auto route = mapValue(d->catalogueRoutes, fromRoute);
    if (!route) return {};
    const CatalogueOwner *srcKey = detail ? &route->detailOwner : &route->pageOwner;
    const auto src = d->catalogue.find(srcKey);
    if (src == d->catalogue.end() || src->second.cursor != cursor || src->second.wireCursor.empty()) return {};
    const auto session = src->second.session;
    const auto method = src->second.method;
    const auto params = src->second.params;
    const auto wireCursor = src->second.wireCursor;
    auto pagination = src->second.pagination;
    const auto &checked = detail ? route->detail : route->page;
    if (checked && checked->session == session) {
        if (detail && checked->detailNext == cursor) pagination.forkQueue(checked->detailItems);
        else if (!detail) {
            const auto &page = std::get<Page>(checked->content);
            if (page.next == cursor) pagination.forkQueue(page.items);
        }
    }
    const auto detailKind = src->second.detailKind;
    d->abandonCatalogue(&newOwner, std::string("stale_navigation"));
    if (d->catalogue.size() >= Wire::maxNavigations) return {};
    const auto forked = muzaiten::native::randomUuidV4();
    d->bindCatalogueOwnerHook(newOwner);
    d->catalogue.insert_or_assign(&newOwner, Impl::CatalogueNavigation{
        session, ++d->nextNavigation, &newOwner, newOwner.aliveToken(),
        method, params, forked, wireCursor, {}, {}, pagination, detailKind, {}});
    return forked;
}
ExtensionCatalogue::Cursor ExtensionHost::seedDetailContinuationCursor(CatalogueOwner &newOwner,
                                                                       const ExtensionCatalogue::Session &session,
                                                                       const ExtensionCatalogue::Reference &detailRef,
                                                                       ExtensionCatalogue::SubjectKind detailKind,
                                                                       int limit, const std::string &wireCursor,
                                                                       const Json &outcome)
{
    using namespace ExtensionCatalogue;
    assert(std::this_thread::get_id() == d->ownerThread);
    if (wireCursor.empty() || wireCursor.size() > Wire::cursorBytes) return {};
    auto wire = Wire::encode(Detail{detailRef, detailKind, {}, std::clamp(limit, 1, 200)}, session.connection);
    if (!wire) return {};
    d->abandonCatalogue(&newOwner, std::string("stale_navigation"));
    if (d->catalogue.size() >= Wire::maxNavigations) return {};
    const auto seeded = muzaiten::native::randomUuidV4();
    d->bindCatalogueOwnerHook(newOwner);
    Wire::Pagination pagination;
    pagination.cursors.insert(wireCursor);
    if (muzaiten::native::getString(outcome, "collection_kind") == std::string("finite") && !muzaiten::native::getBool(outcome, "is_dynamic", false)
        && muzaiten::native::getString(outcome, "next") == wireCursor) {
        if (const auto playable = serviceRouting()->playableServiceItem(session.extension))
            pagination.seedQueue(muzaiten::native::getArrayOrEmpty(outcome, "items"), *playable);
    }
    d->catalogue.insert_or_assign(&newOwner, Impl::CatalogueNavigation{
        session, ++d->nextNavigation, &newOwner, newOwner.aliveToken(),
        std::move(wire->method), std::move(wire->params), seeded, wireCursor, {}, {},
        std::move(pagination), detailKind, {}});
    return seeded;
}
void ExtensionHost::cancel(Async::RequestId request) { d->cancel(request); }
void ExtensionHost::bindPlaybackArtwork(PlayerCore &player)
{
    d->playerConns.clear();
    d->player = &player;
    d->playerAlive = player.aliveToken();
    const auto alive = d->alive.token();
    d->playerConns.push_back(player.playbackSessionEvent.connectScoped(
        alive, [this](const PlaybackSessionEvent &) { d->scheduleAutoUpdate(); }));
    d->playerConns.push_back(player.backend()->stateChanged.connectScoped(
        alive, [this](PlaybackBackend::State) { d->scheduleAutoUpdate(); }));
    const auto refresh = [this] { d->refreshPlaybackArtwork(); d->scheduleAutoUpdate(); };
    d->playerConns.push_back(player.currentTrackChanged.connectScoped(
        alive, [refresh](const Track &, bool) { refresh(); }));
    d->playerConns.push_back(player.serviceArtworkSourceChanged.connectScoped(alive, refresh));
    d->playerConns.push_back(player.currentIndexChanged.connectScoped(
        alive, [refresh](int, bool) { refresh(); }));
    d->playerConns.push_back(player.queueReset.connectScoped(alive, refresh));
    d->playerConns.push_back(player.queueChanged.connectScoped(alive, refresh));
    d->playerConns.push_back(player.queueTracksChanged.connectScoped(
        alive, [refresh](const std::vector<int> &) { refresh(); }));
    d->playerConns.push_back(player.playbackCleared.connectScoped(alive, refresh));
    d->playerConns.push_back(extensionsChanged.connectScoped(alive, refresh));
}

ExtensionArtwork::PlaybackOffer ExtensionHost::playbackArtwork() const
{
    return d->playbackOffer;
}

void ExtensionHost::requestPlaybackArtwork(std::string handle, std::optional<ExtensionArtwork::CachedRendition> cached)
{
    d->requestPlaybackArtwork(handle, std::move(cached));
}


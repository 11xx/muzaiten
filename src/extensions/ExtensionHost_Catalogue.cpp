#include "extensions/ExtensionHostInternal.h"

namespace {
using namespace Qt::StringLiterals;
using muzaiten::extension_host_detail::approvalKey;
using muzaiten::extension_host_detail::failure;
using muzaiten::extension_host_detail::grantFor;
using muzaiten::extension_host_detail::now;
using muzaiten::extension_host_detail::parseExtensionTrackObject;
using muzaiten::extension_host_detail::plainText;
using muzaiten::extension_host_detail::readApproval;

using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

bool validCollectionKind(const Json *value)
{
    if (!value) return true;
    if (!value->is_string()) return false;
    const auto &s = value->get_ref<const std::string &>();
    return s == "finite" || s == "generated" || s == "unknown";
}

void appendCollectionKind(Json &out, const Json &response)
{
    if (jsonqt::boolField(response, "is_dynamic", false)) out["collection_kind"] = "generated";
    else if (const Json *kind = jsonqt::findField(response, "collection_kind")) out["collection_kind"] = *kind;
}
} // namespace
using namespace Qt::StringLiterals;

std::optional<ExtensionReadiness> ExtensionHost::Impl::explicitCapabilityReadiness(const Entry &entry, const QString &capability)
{
    const ExtensionReadiness *effective = nullptr;
    for (const auto &ready : entry.manifest.status.readiness) {
        if (ready.capability != capability) continue;
        if (ready.connection == entry.binding) return ready;
        if (!ready.connection) effective = &ready;
    }
    return effective ? std::optional{*effective} : std::nullopt;
}

QString ExtensionHost::Impl::serviceReadiness(const Entry &entry, const QString &capability)
{
    const ExtensionReadiness *effective = nullptr;
    for (const auto &ready : entry.manifest.status.readiness) {
        if (ready.capability != capability) continue;
        if (ready.connection == entry.binding) { effective = &ready; break; }
        if (!ready.connection) effective = &ready;
    }
    if (!effective) return u"unavailable"_s;
    using enum ExtensionReadiness::State;
    switch (effective->state) {
    case Ready: return {};
    case NeedsSignIn: return u"needs_sign_in"_s;
    case Degraded: return effective->reason.isEmpty() ? u"degraded"_s : effective->reason;
    case Unavailable: return effective->reason == u"storage_unavailable"_s ? effective->reason : u"unavailable"_s;
    }
    Q_UNREACHABLE_RETURN(QString());
}

QString ExtensionHost::Impl::serviceAdmission(const Entry *entry, const ExtensionConnectionRef &connection, const QString &capability)
{
    if (!entry || !entry->enabled || !entry->manifest.status.granted.contains(capability))
        return u"capability_denied"_s;
    const auto approved = readApproval(QString::fromStdString(settings.setting(approvalKey(entry->manifest.status.id).toStdString())));
    if (!grantFor(entry->manifest, approved).contains(capability))
        return u"capability_denied"_s;
    if (!backlogsLoaded || !eligible(*entry) || !live(*entry, entry->generation))
        return u"extension_unavailable"_s;
    const auto *row = currentConnection(*entry);
    if (!row || !entry->binding) {
        const auto readiness = serviceReadiness(*entry, capability);
        return readiness.isEmpty() ? u"stale_connection"_s : readiness;
    }
    if (entry->opening || entry->removing || entry->binding != connection
        || row->status.ref != connection || row->fingerprint != approved.fingerprint)
        return u"stale_connection"_s;
    return serviceReadiness(*entry, capability);
}

Async::Result<ExtensionCatalogue::Result> ExtensionHost::Impl::catalogueFailure(Async::RequestId id, QString code)
{
    const bool stale = code == u"stale_navigation"_s || code == u"stale_connection"_s || code == u"stale_cursor"_s;
    const auto status = stale ? Async::Status::Superseded
        : code == u"canceled"_s ? Async::Status::Canceled : Async::Status::Failed;
    const auto message = code == u"catalogue_limit"_s ? std::string("Catalogue page exceeds the browsing limit.")
        : code == u"stale_cursor"_s ? std::string("Catalogue continuation expired. Refresh the collection.")
        : std::string("Catalogue request did not complete");
    return {id, 0, status, {}, {code.toStdString(), message}};
}

void ExtensionHost::Impl::postCatalogueFailure(muzaiten::native::AliveToken owner, Async::RequestId id, QString code, ExtensionCatalogue::Reply done)
{
    if (owner.alive() && done) post([owner = std::move(owner), failure = catalogueFailure(id, std::move(code)), done = std::move(done)]() mutable {
        if (owner.alive()) done(std::move(failure));
    });
}

void ExtensionHost::Impl::abandonCatalogue(const CatalogueOwner *owner, const QString &code, bool cancelWire)
{
    auto it = catalogue.find(owner);
    if (it == catalogue.end()) return;
    auto navigation = std::move(it.value());
    catalogue.erase(it);
    clearCatalogueOwnerHook(navigation.owner);
    abandonNavigationArtwork(owner, code == u"invalid_catalogue_reply"_s ? u"invalid_resource_reply"_s : code, cancelWire);
    if (!navigation.pending) return;
    auto &pending = *navigation.pending;
    const auto *entry = find(navigation.session.extension);
    if (cancelWire && entry && entry->generation == navigation.session.processGeneration && entry->process)
        entry->process->cancel(pending.id);
    postCatalogueFailure(navigation.ownerAlive, pending.id, code, std::move(pending.done));
}

void ExtensionHost::Impl::clearReadinessInvalidatedRoutes(const QString &extensionId)
{
    for (auto it = readinessInvalidatedRoutes.begin(); it != readinessInvalidatedRoutes.end();) {
        if (it->session.extension == extensionId) it = readinessInvalidatedRoutes.erase(it);
        else ++it;
    }
}

bool ExtensionHost::Impl::sameCatalogueActionContext(const QString &routeId, const ExtensionCatalogue::Session &session,
                                quint64 serial, bool detail) const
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
    if (const auto route = catalogueRoutes.value(routeId)) {
        return route->session && *route->session == session
            && detail == (route->detailSerial != 0)
            && (detail ? route->detailSerial : route->pageSerial) == serial;
    }
    const auto it = readinessInvalidatedRoutes.constFind(routeId);
    if (it == readinessInvalidatedRoutes.cend()) return false;
    return it->session == session
        && detail == (it->detailSerial != 0)
        && (detail ? it->detailSerial : it->pageSerial) == serial;
}

void ExtensionHost::Impl::invalidateCatalogue(const Entry &entry, const QString &code, bool cancelWire,
                         bool preserveReadinessContext)
{
    if (!preserveReadinessContext) {
        clearReadinessInvalidatedRoutes(entry.manifest.status.id);
    }
    for (const auto &route : std::as_const(catalogueRoutes)) {
        if (route->extension != entry.manifest.status.id) continue;
        route->page.reset();
        route->detail.reset();
    }
    for (const auto *owner : catalogue.keys())
        if (catalogue.value(owner).session.extension == entry.manifest.status.id)
            abandonCatalogue(owner, code, cancelWire);
}

void ExtensionHost::Impl::serviceReadinessChanged(Entry &entry, const QString &capability)
{
    if (capability == QStringLiteral("media.resolve")) {
        const auto readiness = explicitCapabilityReadiness(entry, capability);
        const QString connectionId = (readiness && readiness->connection)
            ? readiness->connection->id
            : (entry.binding ? entry.binding->id : QString{});
        if (!readiness || readiness->state == ExtensionReadiness::State::Ready) {
            entry.accountErrors.remove(QStringLiteral("media.resolve"));
            refreshServiceRouting(true);
            mediaResolver.notifySourceReadinessChanged(entry.manifest.status.id, connectionId, true, {}, {});
            return;
        }
        QString code;
        switch (readiness->state) {
        case ExtensionReadiness::State::NeedsSignIn:
            code = QStringLiteral("needs_sign_in");
            break;
        case ExtensionReadiness::State::Degraded:
            code = readiness->reason.isEmpty() ? QStringLiteral("degraded") : readiness->reason;
            break;
        case ExtensionReadiness::State::Unavailable:
            code = readiness->reason == QStringLiteral("storage_unavailable")
                ? readiness->reason : QStringLiteral("unavailable");
            break;
        case ExtensionReadiness::State::Ready:
            break;
        }
        const auto pendingSpec = entry.speculativeResolves.values();
        for (const auto reqId : pendingSpec) cancel(reqId);
        if (readiness->state == ExtensionReadiness::State::NeedsSignIn)
            refreshServiceRouting(true);
        mediaResolver.notifySourceReadinessChanged(
            entry.manifest.status.id, connectionId, false, code, ExtensionProcess::publicReason(readiness->reason));
        return;
    }
    if (capability != ExtensionCatalogue::capability && capability != ExtensionArtwork::capability) return;
    const auto code = serviceReadiness(entry, capability);
    if (code.isEmpty()) {
        if (capability == ExtensionArtwork::capability && !pendingTrackThumbs.isEmpty()) {
            post([this] { pumpPendingTrackThumbnails(); });
        }
        return;
    }
    if (capability == ExtensionCatalogue::capability) {
        invalidateCatalogue(entry, code, true, /*preserveReadinessContext=*/true);
    } else {
        failPendingTrackThumbs(entry.manifest.status.id);
        for (auto it = catalogueRoutes.cbegin(); it != catalogueRoutes.cend(); ++it) {
            auto &route = **it;
            if (route.extension != entry.manifest.status.id || !route.session) continue;
            for (const auto *owner : {&route.pageOwner, &route.detailOwner}) {
                const auto nav = catalogue.find(owner);
                if (nav != catalogue.end()) {
                    nav->artwork.clear();
                    nav->artworkMediaItems.clear();
                }
            }
            q->catalogueArtworkUpdated({it.key(), 0, {}, {}});
        }
        for (auto request : artwork.keys()) {
            const auto it = artwork.constFind(request);
            if (it != artwork.cend() && it->session.extension == entry.manifest.status.id) abandonArtwork(request, code);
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
            if (it == catalogue.end() || it->generation != generation || !it->pending || it->pending->id != requestId) return;
            it->pending->wireReply.emplace(std::move(reply));
            post([this, key, generation, requestId] { deliverCatalogue(key, generation, requestId); });
        });
}

void ExtensionHost::Impl::deliverCatalogue(const CatalogueOwner *owner, quint64 generation, Async::RequestId request)
{
    using namespace ExtensionCatalogue;
    auto it = catalogue.find(owner);
    if (it == catalogue.end() || it->generation != generation || !it->pending || it->pending->id != request) return;
    auto pending = std::move(*it->pending);
    it->pending.reset();
    const auto session = it->session;
    auto *entry = find(session.extension);
    auto reason = serviceAdmission(entry, session.connection, capability);
    if (reason.isEmpty() && (entry->generation != session.processGeneration || entry->approval.fingerprint != session.fingerprint))
        reason = u"stale_connection"_s;
    if (!pending.wireReply->ok()) {
        const QString wireCode = QString::fromStdString(pending.wireReply->error.code);
        const bool sameLiveSession = entry && entry->enabled && !entry->opening && !entry->removing
            && entry->generation == session.processGeneration
            && entry->approval.fingerprint == session.fingerprint
            && entry->binding == session.connection;
        if (sameLiveSession && (wireCode == u"needs_sign_in"_s || wireCode == u"auth_expired"_s)) {
            reason = wireCode;
        } else if (reason.isEmpty()) {
            if (wireCode == u"stale_cursor"_s && !pending.replay && it->pagination.canRestart()) {
                pending.replay.emplace();
                pending.replayDeadline = muzaiten::native::Deadline(60000);
                auto params = it->params;
                params["refresh"] = true;
                it->pending.emplace(std::move(pending));
                return sendCatalogue(*entry, *it, std::move(params));
            }
            reason = wireCode;
            if (reason == u"unknown_item"_s && !std::holds_alternative<Detail>(pending.query))
                reason = u"invalid_catalogue_reply"_s;
        }
    }
    std::optional<Wire::Decoded> decoded;
    if (reason.isEmpty()) {
        decoded = Wire::decode(*pending.wireReply->value, pending.query);
        if (!decoded) reason = u"invalid_catalogue_reply"_s;
        else if (pending.replay) {
            using Step = Wire::QueueReplay::Step;
            const auto step = pending.replay->advance(it->pagination, *decoded);
            if (step == Step::Reject || pending.replayDeadline.hasExpired() || decoded->next == it->wireCursor) {
                reason = u"stale_cursor"_s;
                decoded.reset();
            } else if (step == Step::More) {
                auto params = it->params;
                params["cursor"] = jsonqt::jstr(decoded->next);
                it->pending.emplace(std::move(pending));
                return sendCatalogue(*entry, *it, std::move(params));
            } else {
                it->pagination = std::move(pending.replay->fresh);
            }
        } else if (!(reason = it->pagination.accept(*decoded)).isEmpty()) decoded.reset();
    }
    if (decoded) {
        const auto routing = q->serviceRouting();
        const QString extId = entry->manifest.status.id;
        const std::string extIdStd = extId.toStdString();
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
            if (auto *credits = std::get_if<QVector<Credit>>(&prov.fields.credits)) {
                for (auto &credit : *credits) {
                    if (credit.artist
                        && (effectiveExtensionScope(*routing, extIdStd, credit.artist->reportedScope, credit.artist->ref)
                                != ObservationScope::Public
                            || !isPublicCatalogueArtist(services, *credit.artist))) {
                        credit.artist.reset();
                    }
                }
            }
            if (auto *contributors = std::get_if<QVector<Contributor>>(&prov.fields.contributors)) {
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
                constexpr qsizetype maxProvenanceEntries = 4096;
                while (entry->publicProvenanceOrder.size() >= maxProvenanceEntries) {
                    const ExtensionTrackOwnerKey evicted = entry->publicProvenanceOrder.takeFirst();
                    entry->publicProvenance.erase(evicted);
                    std::scoped_lock lock(publicCache->mutex);
                    publicCache->checkedByOwnerKey.remove(QString::fromStdString(evicted.cacheKey()));
                }
                entry->publicProvenanceOrder.append(key);
            }
            QString checkedTitle;
            if (const auto *t = std::get_if<QString>(&prov.fields.title))
                checkedTitle = plainText(*t);
            if (checkedTitle.isEmpty()) {
                if (const auto *n = std::get_if<QString>(&prov.fields.name))
                    checkedTitle = plainText(*n);
            }
            qint64 checkedDurationMs = 0;
            if (const auto *dur = std::get_if<quint64>(&prov.fields.durationMs); dur && *dur > 0)
                checkedDurationMs = static_cast<qint64>(*dur);
            {
                std::scoped_lock lock(publicCache->mutex);
                publicCache->checkedByOwnerKey.insert(QString::fromStdString(key.cacheKey()), PublicExtensionMetadata{
                    checkedTitle.toStdString(),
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
    if (decoded && entry->manifest.status.granted.contains(ExtensionArtwork::capability)) {
        const auto issue = [&](Item &item) {
            if (!item.artwork) return;
            item.artwork->handle = QString::fromStdString(muzaiten::native::randomUuidV4());
            it->artwork.append(*item.artwork);
            if (item.isTrackLike() && !item.isBatchWrapper()) {
                const std::string &bareItem = (item.listing && !item.listing->source.ref.key.empty())
                    ? item.listing->source.ref.key
                    : item.source.ref.key;
                if (!bareItem.empty()) {
                    it->artworkMediaItems.insert(item.artwork->handle, QString::fromStdString(bareItem));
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
    if (decoded && decoded->next.isEmpty()) {
        it->cursor = {};
        it->wireCursor.clear();
    }
    if (decoded && !decoded->next.isEmpty()) {
        it->cursor = QString::fromStdString(muzaiten::native::randomUuidV4());
        it->wireCursor = std::move(decoded->next);
        if (auto *page = std::get_if<Page>(&decoded->content)) page->next = it->cursor;
        else detailNext = it->cursor;
    } else if (it->artwork.isEmpty() && it->cursor.isEmpty()) {
        clearCatalogueOwnerHook(it->owner);
        catalogue.erase(it);
    }
    if (!pending.done) return;
    if (!reason.isEmpty()) pending.done(catalogueFailure(request, std::move(reason)));
    else pending.done({request, 0, Async::Status::Ok, Result{
        session, std::move(decoded->content), decoded->retainedBytes, std::move(decoded->presentation),
        std::move(decoded->detailItems), detailNext, decoded->detailTotalCount, decoded->detailDynamic,
        std::move(decoded->collectionKind), std::move(decoded->ordering)}, {}});
}

Async::RequestId ExtensionHost::Impl::requestCatalogue(CatalogueOwner &owner, const QString &id, const ExtensionConnectionRef &connection,
                                  ExtensionCatalogue::Query query, ExtensionCatalogue::Reply done)
{
    using namespace ExtensionCatalogue;
    Q_ASSERT(std::this_thread::get_id() == ownerThread);
    const auto requestId = ++nextRequest;
    const auto reject = [&](QString code) {
        postCatalogueFailure(owner.aliveToken(), requestId, std::move(code), std::move(done));
        return requestId;
    };
    const auto cursor = std::visit([](const auto &input) -> Cursor {
        if constexpr (requires { input.cursor; }) return input.cursor;
        return {};
    }, query);
    if (cursor.isEmpty()) abandonCatalogue(&owner, u"stale_navigation"_s);
    auto wire = Wire::encode(query, connection);
    if (!wire) return reject(u"invalid_catalogue_request"_s);
    auto *entry = find(id);
    if (const auto reason = serviceAdmission(entry, connection, capability); !reason.isEmpty()) return reject(reason);
    const Session session{id, entry->approval.fingerprint, entry->generation, connection};
    auto current = catalogue.find(&owner);
    const auto *detail = std::get_if<Detail>(&query);
    if (!cursor.isEmpty() && (current == catalogue.end() || current->pending || current->cursor != cursor
            || (detail && current->detailKind != detail->kind)
            || current->session != session || current->method != wire->method || current->params != wire->params))
        return reject(u"stale_cursor"_s);
    if (std::ranges::count_if(catalogue, [](const auto &nav) { return nav.pending.has_value(); }) >= Wire::maxPending
        || (current == catalogue.end() && catalogue.size() >= Wire::maxNavigations))
        return reject(u"extension_busy"_s);
    if (current == catalogue.end()) {
        bindCatalogueOwnerHook(owner);
        auto scope = wire->params;
        scope.erase("refresh");
        current = catalogue.insert(&owner, {session, ++nextNavigation, &owner, owner.aliveToken(), wire->method, std::move(scope),
                                            {}, {}, {}, {}, {}, detail ? std::optional(detail->kind) : std::nullopt, {}});
    } else {
        wire->params["cursor"] = jsonqt::jstr(current->wireCursor);
    }
    current->pending.emplace(CataloguePending{requestId, std::move(query), std::move(done), {}});
    sendCatalogue(*entry, *current, std::move(wire->params));
    return requestId;
}

void ExtensionHost::Impl::closeCatalogueRoute(const QString &key)
{
    readinessInvalidatedRoutes.remove(key);
    const auto route = catalogueRoutes.take(key);
    if (!route) return;
    abandonCatalogue(&route->pageOwner, u"canceled"_s);
    abandonCatalogue(&route->detailOwner, u"canceled"_s);
    if (auto *entry = find(route->extension)) {
        entry->idleSince = now();
        syncMaintenanceTimer();
    }
}

void ExtensionHost::Impl::failCatalogueRoute(const QString &key, quint64 serial, const QString &code)
{
    closeCatalogueRoute(key);
    q->catalogueUpdated({key, serial, catalogueFailure(0, code)});
}

std::optional<QString> ExtensionHost::Impl::catalogueReadiness(const Entry &entry)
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

void ExtensionHost::Impl::advanceCatalogueRoute(const QString &key)
{
    using namespace ExtensionCatalogue;
    const auto route = catalogueRoutes.value(key);
    if (!route) return;
    const auto fail = [&](const QString &code) { failCatalogueRoute(key, route->openingSerial, code); };
    auto *entry = find(route->extension);
    if (checkingFingerprints && entry && entry->approval.enabled) return;
    if (!entry || !entry->enabled || entry->approval.fingerprint != route->fingerprint
        || !entry->manifest.status.granted.contains(capability)
        || std::ranges::none_of(entry->manifest.status.destinations, [&](const auto &candidate) {
            return candidate.id == route->destination;
        })
        || !grantFor(entry->manifest, readApproval(QString::fromStdString(settings.setting(approvalKey(route->extension).toStdString())))).contains(capability))
        return fail(u"capability_denied"_s);
    if (route->session && (!live(*entry, route->session->processGeneration)
            || entry->binding != route->session->connection || entry->opening))
        return fail(u"stale_connection"_s);
    if (!eligible(*entry) || !entry->manifest.status.granted.contains(u"connections"_s))
        return fail(u"extension_unavailable"_s);
    if (!backlogsLoaded) {
        if (!error.isEmpty()) fail(u"extension_unavailable"_s);
        return;
    }
    const auto *row = currentConnection(*entry);
    if (!row || row->fingerprint != route->fingerprint) {
        return fail(route->account.isEmpty() ? u"needs_sign_in"_s : u"stale_connection"_s);
    }
    if (route->account.isEmpty()) route->account = row->status.ref.id;
    if (row->status.ref.id != route->account || entry->removing) return fail(u"stale_connection"_s);
    if (!route->processGeneration) {
        if (entry->process && entry->process->running() && entry->process->stopping()) return;
        if (!start(*entry, row->status.ref)) return fail(u"extension_unavailable"_s);
        route->processGeneration = entry->generation;
    }
    if (entry->generation != *route->processGeneration || !entry->process || !entry->process->running())
        return fail(u"extension_unavailable"_s);
    if (entry->reopenRejected) return fail(u"stale_connection"_s);
    if (!entry->process->ready() || entry->opening) return;
    const auto readiness = catalogueReadiness(*entry);
    if (!readiness) {
        if (!route->openingSerial) fail(u"extension_unavailable"_s);
        return;
    }
    if (!readiness->isEmpty()) {
        const auto savedSession = route->session;
        const auto savedPageSerial = route->pageSerial;
        const auto savedDetailSerial = route->detailSerial;
        fail(*readiness);
        if (savedSession) {
            if (readinessInvalidatedRoutes.size() >= 64) readinessInvalidatedRoutes.clear();
            readinessInvalidatedRoutes.insert(key, {*savedSession, savedPageSerial, savedDetailSerial});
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

void ExtensionHost::Impl::openCatalogueRoute(const QString &key, quint64 serial, QString extension, QString destination,
                        std::optional<ExtensionCatalogue::Session> session,
                        std::optional<ExtensionCatalogue::Detail> detail)
{
    using namespace ExtensionCatalogue;
    closeCatalogueRoute(key);
    const auto *entry = find(extension);
    if (!entry || catalogueRoutes.size() >= Wire::maxNavigations)
        return failCatalogueRoute(key, serial, u"capability_denied"_s);
    if (session && (!serviceAdmission(entry, session->connection, capability).isEmpty()
            || entry->generation != session->processGeneration || entry->approval.fingerprint != session->fingerprint))
        return failCatalogueRoute(key, serial, u"stale_connection"_s);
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
        const auto current = catalogueRoutes.value(key);
        if (current && current->openingSerial == serial) failCatalogueRoute(key, serial, u"extension_unavailable"_s);
    });
    route->deadline.start(Wire::deadlineMs);
    catalogueRoutes.insert(key, std::move(route));
    advanceCatalogueRoute(key);
}

void ExtensionHost::Impl::queryCatalogueRoute(const QString &key, quint64 serial, ExtensionCatalogue::Query query,
                         const QString &accountPin)
{
    const auto route = catalogueRoutes.value(key);
    if (route && !accountPin.isEmpty()) {
        const auto connection = q->serviceRouting()->connectionForAccountPin(route->extension.toStdString(), accountPin.toStdString());
        if (!connection || !route->session || route->session->connection.id.toStdString() != *connection) {
            q->catalogueUpdated({key, serial, catalogueFailure(0, u"needs_sign_in"_s)});
            return;
        }
    }
    if (!route || !route->session) {
        q->catalogueUpdated({key, serial, catalogueFailure(0, u"extension_unavailable"_s)});
        return;
    }
    advanceCatalogueRoute(key);
    if (catalogueRoutes.contains(key)) sendCatalogueRoute(key, *route, serial, std::move(query));
}

void ExtensionHost::Impl::sendCatalogueRoute(const QString &key, CatalogueRoute &route, quint64 serial, ExtensionCatalogue::Query query)
{
    using namespace ExtensionCatalogue;
    const bool detail = std::holds_alternative<Detail>(query);
    const auto cursor = std::visit([](const auto &input) { return input.cursor; }, query);
    const bool append = !cursor.isEmpty();
    auto &slot = detail ? route.detail : route.page;
    auto &pending = detail ? route.pendingDetail : route.pendingPage;
    auto &activeSerial = detail ? route.detailSerial : route.pageSerial;
    if (const auto *browse = std::get_if<Browse>(&query); browse && browse->destination != route.destination) {
        q->catalogueUpdated({key, serial, catalogueFailure(0, u"invalid_catalogue_request"_s)});
        return;
    }
    if (append && (!slot || pending || cursor != (detail ? slot->detailNext : std::get<Page>(slot->content).next))) {
        q->catalogueUpdated({key, serial, catalogueFailure(0, u"stale_cursor"_s)});
        return;
    }
    if (!detail && !append) closeCatalogueDetail(route);
    const auto previousRequest = slot ? slot->request : 0;
    if (!append) {
        activeSerial = serial;
        slot.reset();
    } else if (activeSerial == serial) {
        // Observation requests also fence clients which reuse a serial.
        slot->request = 0;
    }
    pending = requestCatalogue(detail ? route.detailOwner : route.pageOwner, route.extension,
                     route.session->connection, std::move(query), [this, key, serial, detail, append, previousRequest](auto reply) {
        const auto active = catalogueRoutes.value(key);
        if (!active) return;
        auto &expected = detail ? active->pendingDetail : active->pendingPage;
        if (!expected || expected != reply.request) return;
        expected = 0;
        std::optional<Result> accumulated;
        if (reply.ok() && active->session != reply.value->session)
            reply = catalogueFailure(reply.request, u"stale_connection"_s);
        auto &checked = detail ? active->detail : active->page;
        if (append && !checked) reply = catalogueFailure(reply.request, u"stale_navigation"_s);
        constexpr qsizetype kMaxRouteRetainedBytes = 8 * 1024 * 1024;
        if (reply.ok() && append && checked->retainedBytes + reply.value->retainedBytes > kMaxRouteRetainedBytes)
            reply = catalogueFailure(reply.request, u"catalogue_limit"_s);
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
                const auto rebase = [&](auto &self, QVector<Component> &local, QVector<Component> &global) -> void {
                    for (qsizetype i = 0; i < local.size(); ++i) {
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
                checked->presentation.components += absolute;
                if (detail) {
                    checked->detailItems += delta.detailItems;
                    checked->detailNext = delta.detailNext;
                    checked->detailTotalCount = delta.detailTotalCount;
                    checked->detailDynamic = delta.detailDynamic;
                } else {
                    auto &previous = std::get<Page>(checked->content);
                    const auto &incoming = std::get<Page>(delta.content);
                    previous.items += incoming.items;
                    previous.next = incoming.next;
                    previous.totalCount = incoming.totalCount;
                }
                accumulated = *checked;
            }
            const auto count = [&](auto &self, const QVector<Component> &components) -> void {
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
    abandonCatalogue(&route.detailOwner, u"canceled"_s);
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
    if (!serviceAdmission(entry, session.connection, capability).isEmpty()
        || entry->generation != session.processGeneration || entry->approval.fingerprint != session.fingerprint)
        return std::unexpected(ObservationError{ObservationError::StaleSelection});

    const Item *item = nullptr;
    if (detailChild) {
        if (*selection.row >= 0 && *selection.row < checked->detailItems.size())
            item = &checked->detailItems.at(*selection.row);
    } else if (const auto *page = std::get_if<Page>(&checked->content); page && selection.row) {
        if (*selection.row >= 0 && *selection.row < page->items.size())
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
    if (!serviceAdmission(entry, session.connection, ExtensionCatalogue::capability).isEmpty()
        || !artworkSessionAdmission(session).isEmpty()) return nullptr;
    const auto nav = catalogue.constFind(request.detail ? &route.detailOwner : &route.pageOwner);
    if (nav == catalogue.cend() || nav->session != session || request.handle.isEmpty()) return nullptr;
    const auto found = std::ranges::find(nav->artwork, request.handle, &ExtensionCatalogue::Artwork::handle);
    return found == nav->artwork.end() ? nullptr : &*found;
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
    const auto route = catalogueRoutes.value(request.route);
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
                const auto current = catalogueRoutes.value(request.route);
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
    if (key && request.cached && request.cached->key == *key && request.cached->rgba.size() == side * side * 4) {
        q->catalogueArtworkUpdated({request.route, request.token, std::move(request.cached->rgba), {}});
        return;
    }
    request.cached.reset();
    auto &owner = request.detail ? route->detailOwner : route->pageOwner;
    const auto size = request.size;
    requestArtwork(owner, *route->session, *descriptor, [this, request = std::move(request), key](auto reply) mutable {
        const auto current = catalogueRoutes.value(request.route);
        // A successful append keeps handles live under the newest serial.
        if (current) request.serial = request.detail ? current->detailSerial : current->pageSerial;
        if (!reply.ok() || !current || !routeArtwork(*current, request)) {
            q->catalogueArtworkUpdated({request.route, request.token, {}, {}});
            return;
        }
        q->catalogueArtworkUpdated({request.route, request.token, std::move(reply.value->image.rendition), key});
    }, size);
}

QString ExtensionHost::Impl::artworkSessionAdmission(const ExtensionCatalogue::Session &session)
{
    auto *entry = find(session.extension);
    const auto code = serviceAdmission(entry, session.connection, ExtensionArtwork::capability);
    if (!code.isEmpty()) return code;
    if (entry->generation != session.processGeneration || entry->approval.fingerprint != session.fingerprint)
        return u"stale_connection"_s;
    return {};
}

std::optional<ExtensionHost::Impl::PlaybackArtwork> ExtensionHost::Impl::checkedPlaybackArtwork()
{
    if (shuttingDown) return {};
    const auto *source = (player != nullptr && playerAlive) ? player->currentServiceArtworkSource() : nullptr;
    if (!source || source->connectionId.empty()) return {};
    const QString extIdQ = QString::fromStdString(source->extensionId);
    auto *entry = find(extIdQ);
    if (!entry) return {};
    ExtensionCatalogue::Session session{extIdQ, entry->approval.fingerprint, source->processGeneration,
        {QString::fromStdString(source->connectionId), source->connectionGeneration}};
    if (!artworkSessionAdmission(session).isEmpty()) return {};
    const auto &art = source->artwork;
    ExtensionCatalogue::Artwork descriptor{QString::fromStdString(art.ref),
        art.sha256.empty() ? std::nullopt : std::optional{QByteArray::fromHex(QByteArray::fromStdString(art.sha256))},
        art.width ? std::optional{art.width} : std::nullopt, art.height ? std::optional{art.height} : std::nullopt,
        {}};
    return PlaybackArtwork{std::move(session), std::move(descriptor), QString::fromStdString(source->queueOccurrenceId)};
}

QByteArray ExtensionHost::Impl::scaleRgbaSquare(const QByteArray &src, int srcSide, int dstSide)
{
    if (srcSide <= 0 || dstSide <= 0 || src.size() != srcSide * srcSide * 4) return {};
    if (dstSide == srcSide) return src;
    QByteArray out(dstSide * dstSide * 4, Qt::Uninitialized);
    const auto *sp = reinterpret_cast<const unsigned char *>(src.constData());
    auto *dp = reinterpret_cast<unsigned char *>(out.data());
    for (int dy = 0; dy < dstSide; ++dy) {
        const int sy0 = (dy * srcSide) / dstSide;
        const int sy1 = std::max(sy0 + 1, ((dy + 1) * srcSide) / dstSide);
        for (int dx = 0; dx < dstSide; ++dx) {
            const int sx0 = (dx * srcSide) / dstSide;
            const int sx1 = std::max(sx0 + 1, ((dx + 1) * srcSide) / dstSide);
            quint64 r = 0, g = 0, b = 0, a = 0, cnt = 0;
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
                dp[doff + 0] = static_cast<unsigned char>((r + cnt / 2) / cnt);
                dp[doff + 1] = static_cast<unsigned char>((g + cnt / 2) / cnt);
                dp[doff + 2] = static_cast<unsigned char>((b + cnt / 2) / cnt);
                dp[doff + 3] = static_cast<unsigned char>((a + cnt / 2) / cnt);
            } else {
                dp[doff + 0] = dp[doff + 1] = dp[doff + 2] = dp[doff + 3] = 0;
            }
        }
    }
    return out;
}

bool ExtensionHost::Impl::matchesPlaybackCover(const QString &extId, const QString &connId, const QString &artRef) const
{
    return playbackCover
        && playbackCover->session.extension == extId
        && playbackCover->session.connection.id == connId
        && playbackCover->descriptor.ref == artRef;
}

void ExtensionHost::Impl::deliverSinglePlaybackThumb(const PlaybackArtwork &cover, ExtensionArtwork::Size size,
                                const QString &sha256Hex, QVector<TrackThumbCallback> callbacks)
{
    constexpr int srcSide = static_cast<int>(ExtensionArtwork::playbackSize);
    const int dstSide = static_cast<int>(size);
    QByteArray scaled = scaleRgbaSquare(playbackCoverRgba, srcSide, dstSide);
    std::optional<ExtensionArtwork::CacheKey> admission;
    if (scaled.size() == dstSide * dstSide * 4) {
        ExtensionCatalogue::Artwork verified = cover.descriptor;
        if (!verified.sha256 && playbackCoverSha256 && playbackCoverSha256->size() == 32) {
            verified.sha256 = playbackCoverSha256;
        }
        if (!verified.sha256 && sha256Hex.size() == 64) {
            const QByteArray decoded = QByteArray::fromHex(sha256Hex.toLatin1());
            if (decoded.size() == 32) verified.sha256 = decoded;
        }
        admission = ExtensionArtwork::cacheKey(cover.session, verified, size);
    }
    for (auto &cb : callbacks) {
        if (cb) {
            post([cb = std::move(cb), scaled, dstSide, admission]() mutable {
                cb(scaled, scaled.isEmpty() ? 0 : dstSide, admission,
                   scaled.isEmpty() ? QStringLiteral("decode_failed") : QString{});
            });
        }
    }
}

void ExtensionHost::Impl::deliverPlaybackThumbWaiters(const PlaybackArtwork &cover)
{
    if (playbackCoverThumbWaiters.isEmpty()) return;
    auto waiters = std::exchange(playbackCoverThumbWaiters, {});
    for (auto &w : waiters) {
        deliverSinglePlaybackThumb(cover, w.size, w.sha256Hex, std::move(w.callbacks));
    }
}

void ExtensionHost::Impl::failPlaybackThumbWaiters(const QString &code)
{
    if (playbackCoverThumbWaiters.isEmpty()) return;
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
    const bool hadWaitingCover = !waitingPlaybackCover.isEmpty();
    waitingPlaybackCover = {};
    playbackCoverOfferFresh = false;
    playbackCoverRgba.clear();
    playbackCoverSha256.reset();
    playbackCoverFailureCode.clear();
    failPlaybackThumbWaiters(u"canceled"_s);
    playbackCover = std::move(checked);
    playbackOffer = playbackCover
        ? ExtensionArtwork::PlaybackOffer{QString::fromStdString(muzaiten::native::randomUuidV4()), ExtensionArtwork::cacheKey(
            playbackCover->session, playbackCover->descriptor, ExtensionArtwork::playbackSize)}
        : ExtensionArtwork::PlaybackOffer{};
    if (const auto pending = std::exchange(playbackCoverRequest, 0)) abandonArtwork(pending, u"canceled"_s);
    if (playbackCover) {
        playbackCoverOfferFresh = true;
        const QString offerHandle = playbackOffer.handle;
        postAfter(std::chrono::milliseconds(50), [this, offerHandle] {
            if (shuttingDown || playbackOffer.handle != offerHandle || !playbackCoverOfferFresh) return;
            playbackCoverOfferFresh = false;
            if (playbackCover && playbackCoverRequest == 0 && waitingPlaybackCover.isEmpty()
                && playbackCoverRgba.isEmpty() && !playbackCoverThumbWaiters.isEmpty()) {
                auto waiters = std::exchange(playbackCoverThumbWaiters, {});
                const qint64 deadlineMs = now() + 15000;
                for (auto &w : waiters) {
                    const QString k = playbackCover->session.extension + QLatin1Char('|')
                        + playbackCover->session.connection.id + QLatin1Char('|')
                        + playbackCover->descriptor.ref + QLatin1Char('|')
                        + QString::number(static_cast<int>(w.size));
                    PendingTrackThumb job;
                    job.key = k;
                    job.extensionId = playbackCover->session.extension;
                    job.connectionId = playbackCover->session.connection.id;
                    job.artworkRef = playbackCover->descriptor.ref;
                    job.sha256Hex = std::move(w.sha256Hex);
                    job.size = w.size;
                    job.deadlineMs = deadlineMs;
                    job.callbacks = std::move(w.callbacks);
                    pendingTrackThumbs.append(std::move(job));
                }
                pumpPendingTrackThumbnails();
            }
        });
    }
    q->playbackArtworkChanged();
    if (hadWaitingCover && !pendingTrackThumbs.isEmpty()) {
        post([this] { pumpPendingTrackThumbnails(); });
    }
}

bool ExtensionHost::Impl::ownsPlaybackArtwork(const QString &handle)
{
    return playbackCover && handle == playbackOffer.handle && checkedPlaybackArtwork() == playbackCover;
}

void ExtensionHost::Impl::requestPlaybackArtwork(const QString &handle, std::optional<ExtensionArtwork::CachedRendition> cached)
{
    using namespace ExtensionArtwork;
    playbackCoverOfferFresh = false;
    if (!ownsPlaybackArtwork(handle) || playbackCoverRequest) {
        if (waitingPlaybackCover.isEmpty() && !pendingTrackThumbs.isEmpty()) {
            post([this] { pumpPendingTrackThumbnails(); });
        }
        return;
    }
    waitingPlaybackCover = {};
    const auto key = playbackOffer.key;
    constexpr int side = static_cast<int>(playbackSize);
    if (key && cached && cached->key == *key && cached->rgba.size() == side * side * 4) {
        playbackCoverRgba = cached->rgba;
        playbackCoverSha256 = playbackCover->descriptor.sha256;
        deliverPlaybackThumbWaiters(*playbackCover);
        q->playbackArtworkReady({handle, std::move(cached->rgba), {},
                                 playbackCover->session.extension, playbackCover->session.connection.id});
        if (!pendingTrackThumbs.isEmpty()) {
            post([this] { pumpPendingTrackThumbnails(); });
        }
        return;
    }
    const auto cover = *playbackCover;
    const QString thumbKey = cover.session.extension + QLatin1Char('|')
        + cover.session.connection.id + QLatin1Char('|')
        + cover.descriptor.ref + QLatin1Char('|')
        + QString::number(static_cast<int>(playbackSize));
    if (auto activeIt = activeTrackThumbCallbacks.find(thumbKey); activeIt != activeTrackThumbCallbacks.end()) {
        const auto reqId = ++nextRequest;
        playbackCoverRequest = reqId;
        activeIt.value().append([this, reqId, handle, key, cover](QByteArray rgba, int outSide,
                                                                  std::optional<ExtensionArtwork::CacheKey> admission,
                                                                  QString errCode) {
            if (playbackCoverRequest == reqId) playbackCoverRequest = 0;
            if (!ownsPlaybackArtwork(handle)) return;
            if (outSide == side && rgba.size() == side * side * 4) {
                playbackCoverRgba = rgba;
                playbackCoverSha256 = cover.descriptor.sha256;
                playbackCoverFailureCode.clear();
                deliverPlaybackThumbWaiters(cover);
                q->playbackArtworkReady({handle, std::move(rgba), admission ? admission : key,
                                              cover.session.extension, cover.session.connection.id});
            } else {
                const QString code = errCode.isEmpty() ? QStringLiteral("fetch_failed") : errCode;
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
                                               QString::fromLatin1(verified.sha256->toHex()));
            }
            playbackCoverRgba = reply.value->image.rendition;
            playbackCoverSha256 = verified.sha256;
            playbackCoverFailureCode.clear();
            deliverPlaybackThumbWaiters(cover);
            q->playbackArtworkReady({handle, std::move(reply.value->image.rendition), admission,
                                          cover.session.extension, cover.session.connection.id});
        } else if (ownsPlaybackArtwork(handle)) {
            const QString code = reply.error.code.empty() ? QStringLiteral("fetch_failed") : QString::fromStdString(reply.error.code);
            playbackCoverFailureCode = code;
            failPlaybackThumbWaiters(code);
        }
    }, playbackSize);
}

void ExtensionHost::Impl::postArtworkFailure(muzaiten::native::AliveToken owner, Async::RequestId request,
                               QString code, ExtensionArtwork::Reply done)
{
    if (!owner.alive() || !done) return;
    const auto status = code == u"canceled"_s ? Async::Status::Canceled
        : (code == u"stale_connection"_s || code == u"stale_navigation"_s)
            ? Async::Status::Superseded : Async::Status::Failed;
    post([owner = std::move(owner), request, status, code = std::move(code), done = std::move(done)]() mutable {
        if (owner.alive()) done({request, 0, status, {}, {code.toStdString(), "Artwork request did not complete"}});
    });
}

void ExtensionHost::Impl::abandonArtwork(Async::RequestId request, const QString &code, bool cancelWire)
{
    auto it = artwork.find(request);
    if (it == artwork.end() || !it->done || it->permit->canceled) return;
    it->permit->canceled = true;
    if (it->timer) {
        it->timer->stop();
        it->timer.reset();
    }
    const auto *entry = find(it->session.extension);
    const bool sameProcess = entry && entry->generation == it->session.processGeneration;
    if (it->worker && it->rendition) it->cancellation = code;
    else finishArtworkFailure(it, code);
    if (cancelWire && sameProcess && entry->process) entry->process->cancel(request);
}

void ExtensionHost::Impl::failTrackThumbJob(PendingTrackThumb &job, const QString &code)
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

void ExtensionHost::Impl::failPendingTrackThumbs(const QString &extensionId)
{
    if (pendingTrackThumbs.isEmpty()) return;
    QVector<PendingTrackThumb> remaining;
    remaining.reserve(pendingTrackThumbs.size());
    for (auto &job : pendingTrackThumbs) {
        if (job.extensionId == extensionId) {
            failTrackThumbJob(job, QStringLiteral("extension_unavailable"));
        } else {
            remaining.append(std::move(job));
        }
    }
    pendingTrackThumbs = std::move(remaining);
}

std::optional<ExtensionArtworkDescriptor> ExtensionHost::Impl::authorizedAccountAvatar(
    const Entry &entry, const QString &artworkRef) const
{
    if (artworkRef.isEmpty() || !entry.binding) return std::nullopt;
    if (entry.accountAvatar && entry.accountAvatar->ref == artworkRef) return entry.accountAvatar;
    if (const auto it = entry.listedAccountAvatars.constFind(artworkRef); it != entry.listedAccountAvatars.cend()) {
        return *it;
    }
    return std::nullopt;
}

void ExtensionHost::Impl::retireUnauthorizedAccountAvatars(const Entry &entry, const QString &code)
{
    const QString extId = entry.manifest.status.id;
    for (const auto request : artwork.keys()) {
        const auto it = artwork.constFind(request);
        if (it == artwork.cend() || it->kind != ArtworkKind::AccountAvatar
            || it->session.extension != extId) continue;
        if (!entry.binding || *entry.binding != it->session.connection
            || !authorizedAccountAvatar(entry, it->descriptor.ref)) {
            abandonArtwork(request, code);
        }
    }
    if (pendingTrackThumbs.isEmpty()) return;
    QVector<PendingTrackThumb> remaining;
    remaining.reserve(pendingTrackThumbs.size());
    for (auto &job : pendingTrackThumbs) {
        if (job.accountAvatarMode && job.extensionId == extId
            && (!entry.binding || entry.binding->id != job.connectionId
                || !authorizedAccountAvatar(entry, job.artworkRef))) {
            failTrackThumbJob(job, code);
        } else {
            remaining.append(std::move(job));
        }
    }
    pendingTrackThumbs = std::move(remaining);
}

void ExtensionHost::Impl::pumpPendingTrackThumbnails()
{
    using namespace ExtensionArtwork;
    if (shuttingDown || !waitingPlaybackCover.isEmpty()) return;
    constexpr int bulkLimit = std::max(1, ExtensionArtwork::maxPending - ExtensionArtwork::reservedPrioritySlots);
    qsizetype idx = 0;
    while (idx < pendingTrackThumbs.size() && artwork.size() < ExtensionArtwork::maxPending) {
        // Reserve 2 slots for P0/P1 (Playback / Catalogue / highPriority track art).
        if (!pendingTrackThumbs.at(idx).highPriority && artwork.size() >= bulkLimit) {
            ++idx;
            continue;
        }
        const QString extId = pendingTrackThumbs.at(idx).extensionId;
        auto *entry = find(extId);
        const bool startingOrRunning = entry && entry->enabled && !entry->blocked && !entry->removing
            && entry->manifest.status.granted.contains(ExtensionArtwork::capability)
            && entry->process && entry->process->running();
        if (!startingOrRunning) {
            PendingTrackThumb job = pendingTrackThumbs.takeAt(idx);
            failTrackThumbJob(job, QStringLiteral("extension_unavailable"));
            continue;
        }
        if (!entry->binding) {
            ++idx;
            continue;
        }
        const ExtensionConnectionRef conn = *entry->binding;
        if (conn.id != pendingTrackThumbs.at(idx).connectionId) {
            auto job = pendingTrackThumbs.takeAt(idx);
            failTrackThumbJob(job, QStringLiteral("stale_connection"));
            continue;
        }
        ExtensionCatalogue::Session session{extId, entry->approval.fingerprint, entry->generation, conn};
        const QString admissionErr = artworkSessionAdmission(session);
        if (!admissionErr.isEmpty()) {
            const bool hasArtworkReadiness = std::ranges::any_of(entry->manifest.status.readiness,
                [&](const ExtensionReadiness &r) {
                    return r.capability == ExtensionArtwork::capability
                        && (!r.connection || *r.connection == conn);
                });
            // Keep queued while the helper finishes handshake and reports resource.fetch readiness.
            if (admissionErr == u"extension_unavailable"_s
                || (admissionErr == u"unavailable"_s && !hasArtworkReadiness)) {
                ++idx;
                continue;
            }
            PendingTrackThumb job = pendingTrackThumbs.takeAt(idx);
            failTrackThumbJob(job, admissionErr);
            continue;
        }
        PendingTrackThumb job = pendingTrackThumbs.takeAt(idx);
        if (job.rawBytesMode) {
            std::optional<ExtensionArtworkDescriptor> authorizedAvatar;
            if (job.accountAvatarMode) {
                authorizedAvatar = authorizedAccountAvatar(*entry, job.artworkRef);
                if (!authorizedAvatar) {
                    failTrackThumbJob(job, QStringLiteral("stale_connection"));
                    continue;
                }
            }
            if (activeRawArtworkCallbacks.contains(job.key)) {
                auto &waiters = *activeRawArtworkCallbacks[job.key];
                for (auto &cb : job.rawCallbacks) waiters.append(std::move(cb));
                continue;
            }
            std::optional<QByteArray> shaOpt;
            if (job.sha256Hex.size() == 64) {
                const QByteArray decoded = QByteArray::fromHex(job.sha256Hex.toLatin1());
                if (decoded.size() == 32) shaOpt = decoded;
            }
            if (!shaOpt && authorizedAvatar && authorizedAvatar->sha256) {
                shaOpt = authorizedAvatar->sha256;
            }
            ExtensionCatalogue::Artwork descriptor{
                job.artworkRef, shaOpt,
                authorizedAvatar ? authorizedAvatar->width : std::nullopt,
                authorizedAvatar ? authorizedAvatar->height : std::nullopt,
                QString::fromStdString(muzaiten::native::randomUuidV4()),
                authorizedAvatar ? authorizedAvatar->provisional : false,
            };
            auto waiters = std::make_shared<QVector<RawArtworkWaiter>>(std::move(job.rawCallbacks));
            activeRawArtworkCallbacks.insert(job.key, waiters);
            const auto req = ++nextRequest;
            const int targetSide = job.accountAvatarMode
                ? std::clamp(job.targetTier > 0 ? job.targetTier : 128, 64, 512)
                : std::clamp(job.targetTier > 0 ? job.targetTier : 256, 256, 1200);
            const QString rawKey = job.key;
            const ArtworkKind kind = job.accountAvatarMode ? ArtworkKind::AccountAvatar : ArtworkKind::TrackThumbnail;
            fetchArtwork(req, q, alive.token(), kind, {}, session, descriptor,
                [this, rawKey, waiters](auto reply) mutable {
                    // A withdrawn group may have been replaced under the same locator.
                    if (activeRawArtworkCallbacks.value(rawKey) != waiters) return;
                    activeRawArtworkCallbacks.remove(rawKey);
                    auto callbacks = std::move(*waiters);
                    ExtensionArtwork::VerifiedBytes out;
                    QString errCode;
                    if (reply.ok() && reply.value && !reply.value->image.encoded.isEmpty()) {
                        out.encoded = std::move(reply.value->image.encoded);
                        out.sha256 = std::move(reply.value->image.sha256);
                        out.mime = std::move(reply.value->image.mime);
                        out.width = reply.value->image.width;
                        out.height = reply.value->image.height;
                        out.resolvedRef = std::move(reply.value->image.resolvedRef);
                        out.provisional = reply.value->image.provisional;
                    } else if (!reply.ok()) {
                        errCode = reply.error.code.empty() ? QStringLiteral("fetch_failed") : QString::fromStdString(reply.error.code);
                    } else {
                        errCode = QStringLiteral("decode_failed");
                    }
                    for (auto &w : callbacks) {
                        if (w.callback) w.callback(out, errCode);
                    }
                },
                std::nullopt, targetSide, job.mediaItem);
            continue;
        }
        if (static_cast<int>(job.size) <= static_cast<int>(ExtensionArtwork::playbackSize)
            && matchesPlaybackCover(extId, conn.id, job.artworkRef)) {
            if (!playbackCoverRgba.isEmpty()) {
                deliverSinglePlaybackThumb(*playbackCover, job.size, job.sha256Hex, std::move(job.callbacks));
                continue;
            }
            if (!playbackCoverFailureCode.isEmpty()) {
                const QString code = playbackCoverFailureCode;
                for (auto &cb : job.callbacks) {
                    if (cb) post([cb = std::move(cb), code]() mutable {
                        cb({}, 0, {}, code);
                    });
                }
                continue;
            }
            if (playbackCoverRequest != 0 || !waitingPlaybackCover.isEmpty() || playbackCoverOfferFresh) {
                playbackCoverThumbWaiters.append({job.size, std::move(job.sha256Hex), std::move(job.callbacks)});
                continue;
            }
        }
        if (activeTrackThumbCallbacks.contains(job.key)) {
            auto &waiters = activeTrackThumbCallbacks[job.key];
            for (auto &cb : job.callbacks) waiters.append(std::move(cb));
            continue;
        }
        std::optional<QByteArray> shaOpt;
        if (job.sha256Hex.size() == 64) {
            const QByteArray decoded = QByteArray::fromHex(job.sha256Hex.toLatin1());
            if (decoded.size() == 32) shaOpt = decoded;
        }
        ExtensionCatalogue::Artwork descriptor{job.artworkRef, shaOpt, std::nullopt, std::nullopt, QString::fromStdString(muzaiten::native::randomUuidV4())};
        activeTrackThumbCallbacks.insert(job.key, std::move(job.callbacks));
        const auto req = ++nextRequest;
        const Size size = job.size;
        const int side = static_cast<int>(size);
        const QString thumbKey = job.key;
        fetchArtwork(req, q, alive.token(), ArtworkKind::TrackThumbnail, {}, session, descriptor, [this, thumbKey, session, descriptor, size, side](auto reply) mutable {
            auto callbacks = activeTrackThumbCallbacks.take(thumbKey);
            QByteArray rgba;
            int outSide = 0;
            std::optional<ExtensionArtwork::CacheKey> admission;
            QString errCode;
            if (reply.ok() && reply.value && reply.value->image.rendition.size() == side * side * 4) {
                rgba = std::move(reply.value->image.rendition);
                outSide = side;
                ExtensionCatalogue::Artwork verified = descriptor;
                if (!verified.sha256 && reply.value->image.sha256.size() == 32) {
                    verified.sha256 = reply.value->image.sha256;
                }
                if (verified.sha256 && verified.sha256->size() == 32) {
                    q->trackThumbnailVerified(session.extension, descriptor.ref,
                                                   QString::fromLatin1(verified.sha256->toHex()));
                }
                admission = ExtensionArtwork::cacheKey(session, verified, size);
            } else if (!reply.ok()) {
                errCode = reply.error.code.empty() ? QStringLiteral("fetch_failed") : QString::fromStdString(reply.error.code);
            } else {
                errCode = QStringLiteral("decode_failed");
            }
            for (auto &cb : callbacks) {
                if (cb) cb(rgba, outSide, admission, errCode);
            }
        }, size);
    }
}

void ExtensionHost::Impl::releaseArtworkSlot(QHash<Async::RequestId, ArtworkPending>::iterator it)
{
    const bool awaiting = it->awaitingFetch;
    const auto session = it->session;
    artwork.erase(it);
    if (awaiting && !shuttingDown) {
        post([this, session] { dispatchPinnedArtwork(session); });
    }
    if (!waitingPlaybackCover.isEmpty()) {
        post([this] {
            if (!shuttingDown && !waitingPlaybackCover.isEmpty())
                requestPlaybackArtwork(std::exchange(waitingPlaybackCover, {}), {});
        });
        return;
    }
    if (!pendingTrackThumbs.isEmpty()) {
        post([this] { pumpPendingTrackThumbnails(); });
    }
}

void ExtensionHost::Impl::finishArtworkFailure(QHash<Async::RequestId, ArtworkPending>::iterator it, QString code)
{
    const auto request = it.key();
    auto done = std::move(it->done);
    const auto owner = it->rendition ? alive.token() : it->owner;
    if (!it->worker) releaseArtworkSlot(it);
    postArtworkFailure(owner, request, std::move(code), std::move(done));
}

void ExtensionHost::Impl::abandonNavigationArtwork(const void *owner, const QString &code, bool cancelWire)
{
    for (auto request : artwork.keys()) {
        const auto it = artwork.constFind(request);
        if (it != artwork.cend() && it->key == owner) abandonArtwork(request, code, cancelWire);
    }
}

QString ExtensionHost::Impl::artworkAdmission(const ArtworkPending &pending)
{
    if (!pending.owner.alive()) return u"stale_navigation"_s;
    switch (pending.kind) {
    case ArtworkKind::Catalogue: {
        if (!pending.navigation) return u"stale_navigation"_s;
        const auto current = catalogue.constFind(static_cast<const CatalogueOwner *>(pending.key));
        if (current == catalogue.cend() || current->generation != *pending.navigation)
            return u"stale_navigation"_s;
        break;
    }
    case ArtworkKind::Playback:
        if (!ownsPlaybackArtwork(pending.descriptor.handle))
            return u"stale_connection"_s;
        break;
    case ArtworkKind::TrackThumbnail: {
        auto *entry = find(pending.session.extension);
        if (!entry || !entry->binding || *entry->binding != pending.session.connection)
            return u"stale_connection"_s;
        break;
    }
    case ArtworkKind::AccountAvatar: {
        auto *entry = find(pending.session.extension);
        if (!entry || !entry->binding || *entry->binding != pending.session.connection
            || !authorizedAccountAvatar(*entry, pending.descriptor.ref))
            return u"stale_connection"_s;
        break;
    }
    }
    if (pending.permit->deadline.hasExpired()) return u"timeout"_s;
    return artworkSessionAdmission(pending.session);
}

void ExtensionHost::Impl::artworkWireRequest(Async::RequestId request, const ArtworkPending &pending, const QString &method,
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
    auto ids = artwork.keys();
    std::sort(ids.begin(), ids.end());
    for (const auto id : ids) {
        auto it = artwork.find(id);
        if (it == artwork.end() || !it->awaitingFetch || !it->done || it->permit->canceled
            || it->kind == ArtworkKind::Playback || it->session != session) continue;
        if (!it->root) break;
        const auto reason = artworkAdmission(*it);
        if (!reason.isEmpty()) abandonArtwork(id, reason, false);
        else sendArtworkFetch(id, *it);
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
    params["ticket"] = jsonqt::jstr(job.ticket);
    if (!job.descriptor.ref.isEmpty()) {
        params["ref"] = jsonqt::jstr(job.descriptor.ref);
    }
    if (!job.mediaItem.isEmpty()) {
        params["item"] = jsonqt::jstr(job.mediaItem);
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
    if (it == artwork.end() || !it->done || it->permit->canceled) return;
    auto &pending = *it;
    auto code = artworkAdmission(pending);
    if (code.isEmpty() && !reply.ok()) code = QString::fromStdString(reply.error.code);
    if (!code.isEmpty()) {
        abandonArtwork(request, code);
        return;
    }
    auto file = ExtensionArtwork::stagedFile(*reply.value, pending.ticket, code);
    if (!file) {
        abandonArtwork(request, code);
        return;
    }
    QString replyRef;
    if (const Json *refVal = jsonqt::findField(*reply.value, "ref"); refVal && !refVal->is_null()) {
        if (!refVal->is_string()) {
            abandonArtwork(request, u"invalid_resource_reply"_s);
            return;
        }
        replyRef = jsonqt::qstrVal(*refVal).trimmed();
        if (replyRef.size() > 512 || replyRef.toUtf8().size() > 512
            || replyRef.contains(QChar::Null) || replyRef.contains(u"://"_s)) {
            abandonArtwork(request, u"invalid_resource_reply"_s);
            return;
        }
    }
    const bool replyProvisional = jsonqt::boolField(*reply.value, "provisional", false);
    const bool refChangedByExtension = !replyRef.isEmpty() && replyRef != pending.descriptor.ref;
    pending.replyResolvedRef = replyRef.isEmpty() ? pending.descriptor.ref : replyRef;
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
            if (!checked.error.isEmpty()) {
                if (checked.error == u"invalid_resource_source"_s) {
                    if (auto *entry = find(job.session.extension)) entry->artworkRoot.reset();
                }
                abandonArtwork(id, checked.error);
                return;
            }
            if (auto *entry = find(job.session.extension);
                entry && entry->generation == job.session.processGeneration
                && entry->process && entry->process->running()) {
                auto params = job.session.connection.toJson();
                params["ticket"] = jsonqt::jstr(job.ticket);
                entry->process->request(++nextRequest, u"resource.consumed"_s, std::move(params),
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
    Q_ASSERT(std::this_thread::get_id() == ownerThread);
    const auto request = ++nextRequest;
    const auto reject = [&](QString code) {
        postArtworkFailure((rendition || targetSide > 0) ? alive.token() : owner.aliveToken(), request, std::move(code), std::move(done));
        return request;
    };
    if (!done) return request;
    const auto code = serviceAdmission(find(session.extension), session.connection, ExtensionArtwork::capability);
    if (!code.isEmpty()) return reject(code);
    const auto current = catalogue.constFind(&owner);
    if (current == catalogue.cend() || current->session != session || descriptor.handle.isEmpty()
        || !current->artwork.contains(descriptor))
        return reject(u"stale_navigation"_s);
    const QString mediaItem = current->artworkMediaItems.value(descriptor.handle);
    fetchArtwork(request, &owner, owner.aliveToken(), ArtworkKind::Catalogue, current->generation, session, descriptor, std::move(done), rendition, targetSide, mediaItem);
    return request;
}

void ExtensionHost::Impl::fetchArtwork(Async::RequestId request, const void *key, muzaiten::native::AliveToken owner,
                  ArtworkKind kind, std::optional<quint64> navigation,
                  const ExtensionCatalogue::Session &session, const ExtensionCatalogue::Artwork &descriptor,
                  ExtensionArtwork::Reply done, std::optional<ExtensionArtwork::Size> rendition,
                  int targetSide, QString mediaItem)
{
    if (artwork.size() >= ExtensionArtwork::maxPending) {
        postArtworkFailure((rendition || targetSide > 0) ? alive.token() : owner, request, u"resource_busy"_s, std::move(done));
        return;
    }
    auto timer = std::make_shared<muzaiten::native::NativeTimer>(*loop);
    timer->setSingleShot(true);
    timer->onTimeout([this, request] { abandonArtwork(request, u"timeout"_s); });
    auto pending = artwork.insert(request, {key, std::move(owner), kind, navigation, session, descriptor,
        QString::fromStdString(muzaiten::native::randomUuidV4()), std::move(done),
        std::make_shared<ExtensionArtwork::Permit>(), {}, timer, false, rendition, {}, targetSide, 0,
        std::move(mediaItem), {}, false});
    timer->start(ExtensionArtwork::deadlineMs);
    auto *entry = find(session.extension);
    entry->idleSince = now();
    const QString cachePath = QString::fromStdString(
        (std::filesystem::path(paths.cacheRoot.toStdString()) / session.extension.toStdString()).string());
    if (entry->artworkRoot && entry->artworkRootGeneration == entry->generation
        && ExtensionArtwork::rootMatchesPath(*entry->artworkRoot, cachePath)) {
        artworkRootReady(request, *pending, entry->artworkRoot);
        return;
    }
    entry->artworkRoot.reset();
    runArtworkWorker(request, *pending,
        [path = cachePath, permit = pending->permit] {
            return ExtensionArtwork::pinRoot(path, *permit);
        }, [this](auto id, auto &job, std::shared_ptr<const ExtensionArtwork::Root> root) {
            if (!root) {
                abandonArtwork(id, u"resource_cache_unavailable"_s);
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

Async::RequestId ExtensionHost::requestCatalogue(CatalogueOwner &owner, const QString &id, const ExtensionConnectionRef &connection,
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
    const QString &extensionId, const QString &connectionId, const QString &artworkRef, const QString &sha256Hex,
    ExtensionArtwork::Size size) const
{
    using namespace ExtensionArtwork;
    if (extensionId.isEmpty() || artworkRef.isEmpty() || sha256Hex.size() != 64 || d->shuttingDown) {
        return std::nullopt;
    }
    const QByteArray digest = QByteArray::fromHex(sha256Hex.toLatin1());
    if (digest.size() != 32) return std::nullopt;
    const auto *entry = d->find(extensionId);
    if (!entry || !entry->enabled || entry->removing
        || entry->approval.fingerprint != entry->manifest.fingerprint) return std::nullopt;
    const auto current = serviceRouting()->connectionForAccountPin(extensionId.toStdString(), connectionId.toStdString());
    if (!current) return std::nullopt;
    const auto *stored = d->currentConnection(*entry);
    const auto conn = entry->binding.value_or(stored ? stored->status.ref : ExtensionConnectionRef{});
    if (!current->empty() && conn.id.toStdString() != *current) return std::nullopt;
    if (conn.id.isEmpty()) return std::nullopt;
    ExtensionCatalogue::Session session{extensionId, entry->approval.fingerprint, entry->generation, conn};
    ExtensionCatalogue::Artwork descriptor{artworkRef, digest, std::nullopt, std::nullopt, {}};
    return ExtensionArtwork::cacheKey(session, descriptor, size);
}

Async::RequestId ExtensionHost::requestTrackThumbnail(
    const QString &extensionId, const QString &connectionId, const QString &artworkRef,
    std::function<void(QByteArray, int, std::optional<ExtensionArtwork::CacheKey>)> done,
    const QString &sha256Hex,
    ExtensionArtwork::Size size)
{
    if (!done) return 0;
    return requestTrackThumbnailDetailed(
        extensionId, connectionId, artworkRef,
        [done = std::move(done)](QByteArray rgba, int side, std::optional<ExtensionArtwork::CacheKey> key, QString) mutable {
            done(std::move(rgba), side, std::move(key));
        },
        sha256Hex, size);
}

Async::RequestId ExtensionHost::requestTrackThumbnailDetailed(
    const QString &extensionId, const QString &connectionId, const QString &artworkRef,
    std::function<void(QByteArray, int, std::optional<ExtensionArtwork::CacheKey>, QString)> done,
    const QString &sha256Hex,
    ExtensionArtwork::Size size)
{
    using namespace ExtensionArtwork;
    const auto fail = [this, &done](QString code) -> Async::RequestId {
        if (done) {
            d->post([done = std::move(done), code = std::move(code)]() mutable {
                done({}, 0, {}, std::move(code));
            });
        }
        return 0;
    };
    if (!done) return 0;
    if (extensionId.isEmpty() || artworkRef.isEmpty()) {
        return fail(QStringLiteral("invalid_ref"));
    }
    if (d->shuttingDown) {
        return fail(QStringLiteral("extension_unavailable"));
    }
    auto *entry = d->find(extensionId);
    if (!entry || !entry->enabled || entry->blocked || entry->removing
        || !entry->manifest.status.granted.contains(ExtensionArtwork::capability)) {
        return fail(QStringLiteral("extension_unavailable"));
    }
    const auto current = serviceRouting()->connectionForAccountPin(extensionId.toStdString(), connectionId.toStdString());
    if (!current) {
        return fail(QStringLiteral("stale_connection"));
    }
    ExtensionConnectionRef conn;
    if (entry->binding && entry->process && entry->process->running()) {
        conn = *entry->binding;
        ExtensionCatalogue::Session session{extensionId, entry->approval.fingerprint, entry->generation, conn};
        const QString admissionErr = d->artworkSessionAdmission(session);
        const bool hasArtworkReadiness = std::ranges::any_of(entry->manifest.status.readiness,
            [&](const ExtensionReadiness &r) {
                return r.capability == ExtensionArtwork::capability
                    && (!r.connection || *r.connection == conn);
            });
        if (!admissionErr.isEmpty() && admissionErr != u"extension_unavailable"_s
            && !(admissionErr == u"unavailable"_s && !hasArtworkReadiness)) {
            return fail(admissionErr);
        }
    } else {
        const auto *storedConn = d->currentConnection(*entry);
        const bool hasStoredConn = storedConn && storedConn->fingerprint == entry->manifest.fingerprint;
        if (!hasStoredConn || (!current->empty() && storedConn->status.ref.id.toStdString() != *current)) {
            return fail(QStringLiteral("extension_unavailable"));
        }
        if (!d->start(*entry, storedConn->status.ref)) {
            return fail(QStringLiteral("extension_unavailable"));
        }
        conn = storedConn->status.ref;
    }
    if (!current->empty() && conn.id.toStdString() != *current) {
        return fail(QStringLiteral("stale_connection"));
    }
    if (static_cast<int>(size) <= static_cast<int>(ExtensionArtwork::playbackSize)
        && d->matchesPlaybackCover(extensionId, conn.id, artworkRef)) {
        if (!d->playbackCoverRgba.isEmpty()) {
            d->deliverSinglePlaybackThumb(*d->playbackCover, size, sha256Hex, {std::move(done)});
            return ++d->nextRequest;
        }
        if (!d->playbackCoverFailureCode.isEmpty()) {
            return fail(d->playbackCoverFailureCode);
        }
        if (d->playbackCoverRequest != 0 || !d->waitingPlaybackCover.isEmpty() || d->playbackCoverOfferFresh) {
            d->playbackCoverThumbWaiters.append({size, sha256Hex, {std::move(done)}});
            return ++d->nextRequest;
        }
    }
    const QString key = extensionId + QLatin1Char('|') + conn.id + QLatin1Char('|')
        + artworkRef + QLatin1Char('|') + QString::number(static_cast<int>(size));
    if (const auto activeIt = d->activeTrackThumbCallbacks.find(key); activeIt != d->activeTrackThumbCallbacks.end()) {
        activeIt.value().append(std::move(done));
        return ++d->nextRequest;
    }
    for (auto &queued : d->pendingTrackThumbs) {
        if (queued.key == key) {
            if (queued.sha256Hex.isEmpty() && sha256Hex.size() == 64) queued.sha256Hex = sha256Hex;
            queued.callbacks.append(std::move(done));
            return ++d->nextRequest;
        }
    }
    if (d->pendingTrackThumbs.size() >= 256) {
        return fail(QStringLiteral("resource_busy"));
    }
    Impl::PendingTrackThumb job;
    job.key = key;
    job.extensionId = extensionId;
    job.connectionId = conn.id;
    job.artworkRef = artworkRef;
    job.sha256Hex = sha256Hex;
    job.size = size;
    job.deadlineMs = now() + 20000;
    job.callbacks.append(std::move(done));
    d->pendingTrackThumbs.append(std::move(job));
    d->syncMaintenanceTimer();
    d->pumpPendingTrackThumbnails();
    return ++d->nextRequest;
}
Async::RequestId ExtensionHost::requestTrackArtworkBytes(
    const QString &extensionId, const QString &connectionId, const QString &artworkRef,
    std::function<void(ExtensionArtwork::VerifiedBytes, QString)> done,
    const QString &sha256Hex,
    int targetTier,
    bool highPriority,
    const QString &mediaItem)
{
    using namespace ExtensionArtwork;
    const auto fail = [this, &done](QString code) -> Async::RequestId {
        if (done) {
            d->post([done = std::move(done), code = std::move(code)]() mutable {
                done({}, std::move(code));
            });
        }
        return 0;
    };
    if (!done) return 0;
    const QString trimmedItem = mediaItem.trimmed();
    if (extensionId.isEmpty() || (artworkRef.isEmpty() && trimmedItem.isEmpty())) {
        return fail(QStringLiteral("invalid_ref"));
    }
    if (d->shuttingDown) {
        return fail(QStringLiteral("extension_unavailable"));
    }
    auto *entry = d->find(extensionId);
    if (!entry || !entry->enabled || entry->blocked || entry->removing
        || !entry->manifest.status.granted.contains(ExtensionArtwork::capability)) {
        return fail(QStringLiteral("extension_unavailable"));
    }
    const auto current = serviceRouting()->connectionForAccountPin(extensionId.toStdString(), connectionId.toStdString());
    if (!current) {
        return fail(QStringLiteral("stale_connection"));
    }
    ExtensionConnectionRef conn;
    if (entry->binding && entry->process && entry->process->running()) {
        conn = *entry->binding;
        ExtensionCatalogue::Session session{extensionId, entry->approval.fingerprint, entry->generation, conn};
        const QString admissionErr = d->artworkSessionAdmission(session);
        const bool hasArtworkReadiness = std::ranges::any_of(entry->manifest.status.readiness,
            [&](const ExtensionReadiness &r) {
                return r.capability == ExtensionArtwork::capability
                    && (!r.connection || *r.connection == conn);
            });
        if (!admissionErr.isEmpty() && admissionErr != u"extension_unavailable"_s
            && !(admissionErr == u"unavailable"_s && !hasArtworkReadiness)) {
            return fail(admissionErr);
        }
    } else {
        const auto *storedConn = d->currentConnection(*entry);
        const bool hasStoredConn = storedConn && storedConn->fingerprint == entry->manifest.fingerprint;
        if (!hasStoredConn || (!current->empty() && storedConn->status.ref.id.toStdString() != *current)) {
            return fail(QStringLiteral("extension_unavailable"));
        }
        if (!d->start(*entry, storedConn->status.ref)) {
            return fail(QStringLiteral("extension_unavailable"));
        }
        conn = storedConn->status.ref;
    }
    if (!current->empty() && conn.id.toStdString() != *current) {
        return fail(QStringLiteral("stale_connection"));
    }
    const int clampedSide = std::clamp(targetTier > 0 ? targetTier : 256, 256, 1200);
    const QString key = jsonqt::toJsonQString(Json::array({
        jsonqt::jstr(extensionId), jsonqt::jstr(conn.id), conn.generation, jsonqt::jstr(trimmedItem),
        jsonqt::jstr(artworkRef), jsonqt::jstr(sha256Hex), clampedSide,
    }));
    if (const auto activeIt = d->activeRawArtworkCallbacks.find(key); activeIt != d->activeRawArtworkCallbacks.end()) {
        const auto id = ++d->nextRequest;
        activeIt.value()->append({id, std::move(done)});
        return id;
    }
    for (auto &queued : d->pendingTrackThumbs) {
        if (queued.rawBytesMode && queued.key == key) {
            const bool promote = highPriority && !queued.highPriority;
            if (promote) queued.highPriority = true;
            const auto id = ++d->nextRequest;
            queued.rawCallbacks.append({id, std::move(done)});
            if (promote) d->pumpPendingTrackThumbnails();
            return id;
        }
    }
    if (d->pendingTrackThumbs.size() >= 256) {
        return fail(QStringLiteral("resource_busy"));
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
    job.rawCallbacks.append({id, std::move(done)});
    if (highPriority) {
        const auto firstBulk = std::ranges::find_if(d->pendingTrackThumbs, [](const auto &pending) {
            return !pending.highPriority;
        });
        d->pendingTrackThumbs.insert(firstBulk, std::move(job));
    } else {
        d->pendingTrackThumbs.append(std::move(job));
    }
    d->syncMaintenanceTimer();
    d->pumpPendingTrackThumbnails();
    return id;
}

bool ExtensionHost::canFetchTrackArtwork(const QString &extensionId, const QString &connectionId) const
{
    if (d->shuttingDown || extensionId.isEmpty()) return false;
    const auto it = d->entries.find(extensionId);
    if (it == d->entries.end()) return false;
    const auto &entry = it->second;
    if (!entry.enabled || entry.blocked || entry.removing
        || !entry.manifest.status.granted.contains(ExtensionArtwork::capability)) {
        return false;
    }
    const auto current = serviceRouting()->connectionForAccountPin(extensionId.toStdString(), connectionId.toStdString());
    if (!current) return false;
    if (entry.binding && entry.process && entry.process->running()) {
        if (!current->empty() && entry.binding->id.toStdString() != *current) return false;
        ExtensionCatalogue::Session session{extensionId, entry.approval.fingerprint, entry.generation, *entry.binding};
        const QString admissionErr = d->artworkSessionAdmission(session);
        const bool hasArtworkReadiness = std::ranges::any_of(entry.manifest.status.readiness,
            [&](const ExtensionReadiness &r) {
                return r.capability == ExtensionArtwork::capability
                    && (!r.connection || *r.connection == *entry.binding);
            });
        return admissionErr.isEmpty()
            || admissionErr == u"extension_unavailable"_s
            || (admissionErr == u"unavailable"_s && !hasArtworkReadiness);
    }
    const auto *storedConn = Impl::currentConnection(entry);
    const bool hasStoredConn = storedConn && storedConn->fingerprint == entry.manifest.fingerprint;
    if (!hasStoredConn || (!current->empty() && storedConn->status.ref.id.toStdString() != *current)) {
        return false;
    }
    return true;
}

std::optional<ExtensionArtworkDescriptor> ExtensionHost::activeAccountAvatar(const QString &extensionId) const
{
    if (d->shuttingDown || extensionId.isEmpty()) return std::nullopt;
    const auto it = d->entries.find(extensionId);
    if (it == d->entries.end() || !it->second.binding) return std::nullopt;
    return it->second.accountAvatar;
}

bool ExtensionHost::canFetchAccountAvatar(const QString &extensionId, const QString &connectionId,
                                          const QString &artworkRef) const
{
    if (d->shuttingDown || extensionId.isEmpty() || artworkRef.isEmpty()) return false;
    const auto it = d->entries.find(extensionId);
    if (it == d->entries.end()) return false;
    const auto &entry = it->second;
    if (!entry.enabled || entry.blocked || entry.removing
        || !entry.manifest.status.granted.contains(ExtensionArtwork::capability)) {
        return false;
    }
    if (!entry.binding || !entry.process || !entry.process->running()) return false;
    if (!connectionId.isEmpty() && entry.binding->id != connectionId) return false;
    if (!d->authorizedAccountAvatar(entry, artworkRef)) return false;
    ExtensionCatalogue::Session session{extensionId, entry.approval.fingerprint, entry.generation, *entry.binding};
    const QString admissionErr = d->artworkSessionAdmission(session);
    const bool hasArtworkReadiness = std::ranges::any_of(entry.manifest.status.readiness,
        [&](const ExtensionReadiness &r) {
            return r.capability == ExtensionArtwork::capability
                && (!r.connection || *r.connection == *entry.binding);
        });
    return admissionErr.isEmpty()
        || admissionErr == u"extension_unavailable"_s
        || (admissionErr == u"unavailable"_s && !hasArtworkReadiness);
}

Async::RequestId ExtensionHost::requestAccountAvatarBytes(
    const QString &extensionId, const QString &connectionId, const QString &artworkRef,
    std::function<void(ExtensionArtwork::VerifiedBytes, QString)> done,
    const QString &sha256Hex, int targetTier, bool highPriority)
{
    using namespace ExtensionArtwork;
    const auto fail = [this, &done](QString code) -> Async::RequestId {
        if (done) {
            d->post([done = std::move(done), code = std::move(code)]() mutable {
                done({}, std::move(code));
            });
        }
        return 0;
    };
    if (!done) return 0;
    if (extensionId.isEmpty() || artworkRef.isEmpty()) {
        return fail(QStringLiteral("invalid_ref"));
    }
    if (d->shuttingDown) {
        return fail(QStringLiteral("extension_unavailable"));
    }
    auto *entry = d->find(extensionId);
    if (!entry || !entry->enabled || entry->blocked || entry->removing
        || !entry->manifest.status.granted.contains(ExtensionArtwork::capability)) {
        return fail(QStringLiteral("extension_unavailable"));
    }
    if (!entry->binding || !entry->process || !entry->process->running()) {
        return fail(QStringLiteral("stale_connection"));
    }
    const ExtensionConnectionRef conn = *entry->binding;
    if (!connectionId.isEmpty() && conn.id != connectionId) {
        return fail(QStringLiteral("stale_connection"));
    }
    const auto authorized = d->authorizedAccountAvatar(*entry, artworkRef);
    if (!authorized) {
        return fail(QStringLiteral("stale_connection"));
    }
    ExtensionCatalogue::Session session{extensionId, entry->approval.fingerprint, entry->generation, conn};
    const QString admissionErr = d->artworkSessionAdmission(session);
    const bool hasArtworkReadiness = std::ranges::any_of(entry->manifest.status.readiness,
        [&](const ExtensionReadiness &r) {
            return r.capability == ExtensionArtwork::capability
                && (!r.connection || *r.connection == conn);
        });
    if (!admissionErr.isEmpty() && admissionErr != u"extension_unavailable"_s
        && !(admissionErr == u"unavailable"_s && !hasArtworkReadiness)) {
        return fail(admissionErr);
    }
    const QString effectiveSha = !sha256Hex.isEmpty() ? sha256Hex : authorized->sha256Hex();
    const int clampedSide = std::clamp(targetTier > 0 ? targetTier : 128, 64, 512);
    const QString key = jsonqt::toJsonQString(Json::array({
        "account_avatar", jsonqt::jstr(extensionId), jsonqt::jstr(conn.id), conn.generation,
        jsonqt::jstr(artworkRef), jsonqt::jstr(effectiveSha), clampedSide,
    }));
    if (const auto activeIt = d->activeRawArtworkCallbacks.find(key); activeIt != d->activeRawArtworkCallbacks.end()) {
        const auto id = ++d->nextRequest;
        activeIt.value()->append({id, std::move(done)});
        return id;
    }
    for (auto &queued : d->pendingTrackThumbs) {
        if (queued.rawBytesMode && queued.accountAvatarMode && queued.key == key) {
            const bool promote = highPriority && !queued.highPriority;
            if (promote) queued.highPriority = true;
            const auto id = ++d->nextRequest;
            queued.rawCallbacks.append({id, std::move(done)});
            if (promote) d->pumpPendingTrackThumbnails();
            return id;
        }
    }
    if (d->pendingTrackThumbs.size() >= 256) {
        return fail(QStringLiteral("resource_busy"));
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
    job.rawCallbacks.append({id, std::move(done)});
    if (highPriority) {
        const auto firstBulk = std::ranges::find_if(d->pendingTrackThumbs, [](const auto &pending) {
            return !pending.highPriority;
        });
        d->pendingTrackThumbs.insert(firstBulk, std::move(job));
    } else {
        d->pendingTrackThumbs.append(std::move(job));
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
            || !entry.manifest.status.granted.contains(ExtensionArtwork::capability)) continue;
        if (!d->settings.setSetting(Impl::artworkClearKey(id).toStdString(), muzaiten::native::randomUuidV4())) {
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
    for (qsizetype i = 0; i < d->pendingTrackThumbs.size(); ++i) {
        auto &job = d->pendingTrackThumbs[i];
        if (!job.rawBytesMode) continue;
        for (qsizetype wi = 0; wi < job.rawCallbacks.size(); ++wi) {
            if (job.rawCallbacks.at(wi).id != requestId) continue;
            auto cb = std::move(job.rawCallbacks[wi].callback);
            job.rawCallbacks.removeAt(wi);
            if (job.rawCallbacks.isEmpty()) {
                d->pendingTrackThumbs.removeAt(i);
                d->syncMaintenanceTimer();
            }
            if (cb) {
                d->post([cb = std::move(cb)]() mutable {
                    cb({}, QStringLiteral("superseded"));
                });
            }
            return true;
        }
    }
    // Detach only this waiter. The provider may still finish the underlying request.
    for (auto it = d->activeRawArtworkCallbacks.begin(); it != d->activeRawArtworkCallbacks.end(); ++it) {
        auto &group = *it.value();
        const auto found = std::ranges::find(group, requestId, &Impl::RawArtworkWaiter::id);
        if (found == group.end()) continue;
        auto cb = std::move(found->callback);
        group.erase(found);
        if (group.isEmpty()) d->activeRawArtworkCallbacks.erase(it);
        if (cb) d->post([cb = std::move(cb)]() mutable {
            cb({}, QStringLiteral("superseded"));
        });
        return true;
    }
    return false;
}
void ExtensionHost::closeCatalogue(CatalogueOwner &owner) { d->abandonCatalogue(&owner, u"canceled"_s); }
std::optional<ExtensionCatalogue::Session> ExtensionHost::readyTrackSession(
    const Track &track, const QString &capability) const
{
    const auto media = MediaRef::fromUri(track.path);
    if (!media || !track.hasServiceSource() || track.missing) return {};
    const auto routing = serviceRouting();
    const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
    if (route.status != ServiceRouteResult::Status::Routed || route.extensionId != media->extensionId
        || route.uri != track.path)
        return {};
    const QString routeExtQ = QString::fromStdString(route.extensionId);
    const auto *entry = d->find(routeExtQ);
    if (!entry) return {};
    if (capability == u"radio"_s) {
        const auto approval = readApproval(QString::fromStdString(d->settings.setting(approvalKey(routeExtQ).toStdString())));
        if (!grantFor(entry->manifest, approval).contains(capability)
            || !grantFor(entry->manifest, approval).contains(u"media.resolve"_s)
            || !d->eligible(*entry) || !d->live(*entry, entry->generation))
            return {};
        if (const auto ready = d->explicitCapabilityReadiness(*entry, capability);
            ready && ready->state != ExtensionReadiness::State::Ready)
            return {};
        if (!entry->manifest.status.granted.contains(u"connections"_s)) {
            if (!route.connectionId.empty()) return {};
            return ExtensionCatalogue::Session{routeExtQ, approval.fingerprint, entry->generation, {}};
        }
    }
    if (!entry->binding || routing->artworkConnection(route) != entry->binding->id.toStdString()
        || !d->serviceAdmission(entry, *entry->binding, capability == u"radio"_s ? u"media.resolve"_s : capability).isEmpty())
        return {};
    return ExtensionCatalogue::Session{routeExtQ, entry->approval.fingerprint, entry->generation, *entry->binding};
}

bool ExtensionHost::canStartTrackRadio(const Track &track) const
{
    if (readyTrackSession(track, u"radio"_s).has_value()) return true;
    const auto media = MediaRef::fromUri(track.path);
    if (!media || !track.hasServiceSource() || track.missing) return false;
    const auto routing = serviceRouting();
    const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
    if (route.status != ServiceRouteResult::Status::Routed || route.extensionId != media->extensionId
        || route.uri != track.path)
        return false;
    const QString routeExtQ = QString::fromStdString(route.extensionId);
    const auto *entry = d->find(routeExtQ);
    if (!entry || !d->backlogsLoaded || !d->eligible(*entry) || entry->removing || entry->opening
        || entry->reopenRejected)
        return false;
    // Allow radio availability when an enabled helper is merely idle-stopped;
    // if the helper is live and readyTrackSession missed, admission failed for a real reason.
    if (d->live(*entry, entry->generation)) return false;
    const auto approval = readApproval(QString::fromStdString(d->settings.setting(approvalKey(routeExtQ).toStdString())));
    const auto granted = grantFor(entry->manifest, approval);
    if (!entry->manifest.status.granted.contains(u"radio"_s)
        || !entry->manifest.status.granted.contains(u"media.resolve"_s)
        || !granted.contains(u"radio"_s)
        || !granted.contains(u"media.resolve"_s))
        return false;
    if (const auto ready = d->explicitCapabilityReadiness(*entry, u"radio"_s);
        ready && ready->state != ExtensionReadiness::State::Ready)
        return false;
    if (const auto ready = d->explicitCapabilityReadiness(*entry, u"media.resolve"_s);
        ready && ready->state != ExtensionReadiness::State::Ready)
        return false;
    if (!entry->manifest.status.granted.contains(u"connections"_s)) {
        return route.connectionId.empty();
    }
    const auto *storedConn = d->currentConnection(*entry);
    if (!storedConn || storedConn->removed || storedConn->status.retired
        || storedConn->fingerprint != approval.fingerprint)
        return false;
    return routing->artworkConnection(route) == storedConn->status.ref.id.toStdString();
}

QString ExtensionHost::declaredEntityDestination(const ExtensionCatalogue::Session &session,
                                                 const ExtensionCatalogue::Detail &detail) const
{
    const auto *entry = d->find(session.extension);
    if (!entry || entry->manifest.status.destinations.isEmpty()
        || !ExtensionCatalogue::Wire::encode(detail, session.connection))
        return {};
    using ExtensionCatalogue::SubjectKind;
    QStringView subject;
    switch (detail.kind) {
    case SubjectKind::Artist: subject = u"artist"; break;
    case SubjectKind::Release: subject = u"release"; break;
    default: return {};
    }
    const auto item = entry->manifest.status.serviceItemFor(subject);
    if (!item || item->service != detail.ref.service || item->item != detail.ref.item) return {};
    return entry->manifest.status.destinations.first().id;
}

void ExtensionHost::openCatalogueDetailRoute(QString route, quint64 serial, const ExtensionCatalogue::Session &session,
                                             QString destination, ExtensionCatalogue::Detail detail)
{
    d->openCatalogueRoute(route, serial, session.extension, std::move(destination), session, std::move(detail));
}

void ExtensionHost::openCatalogueRoute(QString route, quint64 serial, QString extension, QString destination)
{
    d->openCatalogueRoute(route, serial, std::move(extension), std::move(destination));
}
bool ExtensionHost::hasCatalogueRoute(QString route) const
{
    return d->catalogueRoutes.contains(route);
}
void ExtensionHost::queryCatalogueRoute(QString route, quint64 serial, ExtensionCatalogue::Query query,
                                        const QString &accountPin)
{
    d->queryCatalogueRoute(route, serial, std::move(query), accountPin);
}
ExtensionCatalogue::PrepareObservation
ExtensionHost::prepareCatalogueObservation(const ExtensionCatalogue::ObservationSelection &selection)
{
    Q_ASSERT(std::this_thread::get_id() == d->ownerThread);
    using namespace ExtensionCatalogue;
    using muzaiten::musicdata::RecordKind;
    const auto route = d->catalogueRoutes.value(selection.route);
    if (!route) return std::unexpected(ObservationError{ObservationError::StaleSelection});
    const auto item = d->selectedCatalogueItem(*route, selection);
    if (!item) return std::unexpected(item.error());
    if ((*item)->isBatchWrapper()) return std::unexpected(ObservationError{ObservationError::BrowseOnly});

    const auto *entry = d->find(route->session->extension);
    if (!entry) return std::unexpected(ObservationError{ObservationError::StaleSelection});

    const auto routing = serviceRouting();
    if (!routing->observationOwnersReady())
        return std::unexpected(ObservationError{ObservationError::MissingTrackOwnership});
    const std::string routeExtStd = route->session->extension.toStdString();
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

    const QStringList &declaredServices = entry->manifest.status.services;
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

    QString ownerAccount = route->session->connection.id;
    if (ownerAccount.isEmpty() && ext && !ext->hasAccountConnections())
        ownerAccount = QString::fromUtf8(extensionOwnerAccountToken.data(), static_cast<qsizetype>(extensionOwnerAccountToken.size()));
    const bool needsAccountOwner = subjectScope == ObservationScope::Account
        || (listingScope && *listingScope == ObservationScope::Account);
    if (needsAccountOwner && ownerAccount.isEmpty())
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
std::expected<muzaiten::domain::AdmitObservation, QString>
ExtensionHost::prepareExtensionTrackObservation(const Track &track) const
{
    using namespace ExtensionCatalogue;
    const auto ref = MediaRef::fromUri(track.path);
    if (!ref || ref->extensionId.empty() || ref->item.empty())
        return std::unexpected(QStringLiteral("Track is not a valid extension media item"));
    if (track.extensionConnectionId == extensionOwnerAccountToken)
        return std::unexpected(QStringLiteral("Invalid extension account pin"));

    const auto routing = serviceRouting();
    if (!routing->observationOwnersReady())
        return std::unexpected(QStringLiteral("Extension account storage is not ready"));
    const auto ext = routing->extension(ref->extensionId);
    const auto refs = routing->derivePlaybackRefs(ref->extensionId, ref->item);
    const Impl::Entry *hostEntry = d->find(QString::fromStdString(ref->extensionId));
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
            return std::unexpected(QStringLiteral("Unexpected account pin on connectionless extension"));
        const auto active = routing->connectionForAccountPin(ref->extensionId, track.extensionConnectionId);
        if (!active || active->empty())
            return std::unexpected(QStringLiteral("Track account pin does not match the active account"));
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
                for (const QString &raw : checkedProv->listingIdentifiers) {
                    if (const auto norm = muzaiten::musicdata::normalizeIdentifier(raw.toStdString(), false);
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
            return std::unexpected(QStringLiteral("Extension account is not connected"));
        if (acctOwner->account == "media" || acctOwner->account == extensionOwnerAccountToken) {
            if (ext->activeConnectionId.empty())
                return std::unexpected(QStringLiteral("Extension account is not connected"));
            if (ext->eligibleAccounts().size() > 1)
                return std::unexpected(QStringLiteral("Choose an account to observe this item"));
            account = ext->activeConnectionId;
        } else {
            const auto active = routing->connectionForAccountPin(ref->extensionId, acctOwner->account);
            if (!active || active->empty())
                return std::unexpected(QStringLiteral("Track account pin does not match the active account"));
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
        const QString title = plainText(QString::fromStdString(display.title));
        item.fields.title = title.isEmpty() ? QString::fromStdString(ref->item) : title;
        if (display.durationMs > 0) item.fields.durationMs = static_cast<quint64>(display.durationMs);

        const QString artist = plainText(QString::fromStdString(display.artistName));
        if (!artist.isEmpty()) {
            Credit credit;
            credit.name = artist;
            const QString artistKey = QString::fromStdString(track.extensionArtistKey).trimmed();
            if (!artistKey.isEmpty() && !artistKey.startsWith(QLatin1String("name-"))) {
                const auto artistServiceItem = ext ? ext->serviceItemFor("artist") : std::nullopt;
                if (scope == ObservationScope::Public) {
                    if (artistServiceItem) {
                        const Reference artistRef{artistServiceItem->service, artistServiceItem->item, artistKey.toStdString()};
                        if (effectiveExtensionScope(*routing, ref->extensionId, ReportedScope::Public, artistRef)
                            == ObservationScope::Public) {
                            credit.artist = Source{artistRef, ReportedScope::Public};
                        }
                    }
                } else if (artistServiceItem && !artistServiceItem->service.empty() && !artistServiceItem->item.empty()) {
                    credit.artist = Source{{artistServiceItem->service, artistServiceItem->item, artistKey.toStdString()},
                                           ReportedScope::Account};
                }
            }
            item.fields.credits = QVector<Credit>{std::move(credit)};
        }

        const QString date = QString::fromStdString(track.date).trimmed();
        if (!date.isEmpty()) {
            const auto isDigit = [](QChar c) noexcept { return c >= u'0' && c <= u'9'; };
            bool matchesIso = (date.size() == 4 || date.size() == 7 || date.size() == 10);
            for (qsizetype i = 0; matchesIso && i < 4; ++i) matchesIso = isDigit(date[i]);
            if (matchesIso && date.size() >= 7) {
                matchesIso = date[4] == u'-' && isDigit(date[5]) && isDigit(date[6]);
            }
            if (matchesIso && date.size() == 10) {
                matchesIso = date[7] == u'-' && isDigit(date[8]) && isDigit(date[9]);
            }
            if (matchesIso) {
                const int year = date.first(4).toInt();
                const int month = date.size() >= 7 ? date.sliced(5, 2).toInt() : 1;
                const int day = date.size() == 10 ? date.last(2).toInt() : 1;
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
        const QString rawIsrc = QString::fromStdString(track.isrc).trimmed();
        if (!rawIsrc.isEmpty() && rawIsrc.size() <= 32 && !rawIsrc.contains(QLatin1String("://"))) {
            const std::string candidate = rawIsrc.startsWith(QLatin1String("isrc:"), Qt::CaseInsensitive)
                ? rawIsrc.toStdString()
                : ("isrc:" + rawIsrc.toStdString());
            if (const auto normalized = muzaiten::musicdata::normalizeIdentifier(candidate, false);
                normalized && normalized->starts_with("isrc:")) {
                sortedIds.insert(*normalized);
            }
        }
        if (!sortedIds.empty()) {
            QVector<QString> ids;
            ids.reserve(static_cast<qsizetype>(sortedIds.size()));
            for (const std::string &id : sortedIds) ids.append(QString::fromStdString(id));
            item.fields.identifiers = std::move(ids);
        }
    }

    PreparedObservation::Spec spec;
    spec.subjectScope = scope;
    spec.listingScope = scope;
    if (ext) {
        for (const std::string &svc : ext->services)
            spec.declaredServices.append(QString::fromStdString(svc));
    }
    spec.extension = QString::fromStdString(ref->extensionId);
    spec.account = QString::fromStdString(account);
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
    Q_ASSERT(std::this_thread::get_id() == d->ownerThread);
    Q_ASSERT(!d->hasCatalogueOwner());
    d->catalogueOwner = &owner;
    d->catalogueOwnerAlive = owner.aliveToken();
}
void ExtensionHost::admitCatalogue(ExtensionCatalogue::AdmissionRequest request, ExtensionCatalogue::AdmissionReply reply)
{
    Q_ASSERT(std::this_thread::get_id() == d->ownerThread);
    using namespace ExtensionCatalogue;
    using namespace muzaiten::domain;
    if (!d->hasCatalogueOwner() || d->shuttingDown) {
        reply(std::unexpected(CoreError{CoreErrorCode::Unopened, "Catalogue admission is unavailable"}));
        return;
    }
    if (request.id.isEmpty()) {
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
        request.id.toStdString(),
        AdmitObservation{std::make_shared<PreparedObservation>(std::move(*checked))}, {}}, reply);
    if (!submitted) reply(std::unexpected(submitted.error()));
}
std::optional<ExtensionCatalogue::CheckedAction>
ExtensionHost::checkedCatalogueAction(const ExtensionCatalogue::ActionSelection &selection)
{
    using namespace ExtensionCatalogue;
    using enum Component::Action;
    const auto route = d->catalogueRoutes.value(selection.route);
    if (!route || !route->session || *route->session != selection.session || !selection.serial
        || selection.detail != (route->detailSerial != 0)
        || (selection.detail ? route->detailSerial : route->pageSerial) != selection.serial) return {};
    const auto &checked = selection.detail ? route->detail : route->page;
    auto *entry = d->find(selection.session.extension);
    if (!checked || !d->serviceAdmission(entry, selection.session.connection, capability).isEmpty()
        || entry->generation != selection.session.processGeneration
        || entry->approval.fingerprint != selection.session.fingerprint) return {};

    const auto find = [&](const auto &self, const QVector<Component> &components) -> const Component * {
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
        if (const auto *page = std::get_if<Page>(&checked->content); page && component->actionRow < page->items.size())
            item = &page->items.at(component->actionRow);
        if (!item || item->source.ref != selection.subject) return {};
        subject = *item;
    } else if (selection.subject != Reference{}) {
        return {};
    }

    const auto granted = [&](const QString &name) {
        const auto approval = readApproval(QString::fromStdString(d->settings.setting(approvalKey(selection.session.extension).toStdString())));
        return entry->manifest.status.granted.contains(name) && grantFor(entry->manifest, approval).contains(name);
    };
    std::optional<CatalogueInvocation> invoke;
    if (component->action == Invoke) {
        const auto &actions = entry->manifest.status.actions;
        const auto declared = std::ranges::find(actions, component->target, &ExtensionAction::id);
        if (declared == actions.end() || !declared->catalogue || !granted(u"actions"_s)) return {};
        invoke = declared->catalogue;
    }
    const bool directQueue = component->action == Enqueue || component->action == PlayNow || component->action == PlayNext;
    const bool invokeQueue = invoke && invoke->outcome != u"message"_s;
    if (directQueue && (!granted(u"media.resolve"_s) || component->actionRow < 0 || !subject.isDeliverable()))
        return {};
    if (invokeQueue && (!granted(u"media.resolve"_s) || component->actionRow < 0))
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
    Json binding = {{"action", jsonqt::jstr(checked->component.target)},
                    {"route_serial", static_cast<qint64>(selection.serial)}};
    if (!ref.key.empty()) {
        binding["subject"] = Json{{"service", ref.service},
                                  {"item", ref.item},
                                  {"key", ref.key}};
    }
    auto params = selection.session.connection.toJson();
    for (auto it = binding.begin(); it != binding.end(); ++it) params[it.key()] = it.value();
    params["input"] = std::move(input);
    params["outcome"] = jsonqt::jstr(checked->invocation->outcome);
    const bool singlePlayable = checked->item.isDeliverable();
    d->request(selection.session.extension, u"actions.invoke"_s, params,
        [this, selection, binding, expected = checked->invocation->outcome, singlePlayable, reply](Async::Result<Json> result) {
            if (!result.ok()) {
                const bool authError = result.error.code == u"needs_sign_in"_s || result.error.code == u"auth_expired"_s;
                if (authError && d->sameCatalogueActionContext(selection.route, selection.session, selection.serial, selection.detail))
                    return reply(Json{{"error", "Sign-in required. Open Accounts and activity to connect or sign in."}});
                if (!checkedCatalogueAction(selection))
                    return reply(Json{{"error", "Catalogue action is stale or unavailable."}});
                return reply(Json{{"error", "Catalogue action did not complete."}});
            }
            if (!checkedCatalogueAction(selection))
                return reply(Json{{"error", "Catalogue action is stale or unavailable."}});
            const auto &response = *result.value;
            const Json *respBinding = jsonqt::findField(response, "binding");
            if (!respBinding || *respBinding != binding || jsonqt::qstr(response, "kind") != expected)
                return reply(Json{{"error", "Extension returned a mismatched catalogue action outcome."}});
            if (expected == u"message"_s) {
                const Json *message = jsonqt::findField(response, "text");
                if (!message || !message->is_string() || message->get_ref<const std::string &>().size() > 1024 || response.size() != 5)
                    return reply(Json{{"error", "Extension returned an invalid catalogue action message."}});
                return reply(Json{{"message", jsonqt::jstr(plainText(jsonqt::qstrVal(*message)))}});
            }
            if (const Json *rawItems = jsonqt::findField(response, "items")) {
                const Json *nextVal = jsonqt::findField(response, "next");
                const Json *dynamicVal = jsonqt::findField(response, "is_dynamic");
                const Json *kind = jsonqt::findField(response, "collection_kind");
                const size_t expectedSize = 5u + (nextVal != nullptr) + (dynamicVal != nullptr) + (kind != nullptr);
                const QString nextToken = nextVal ? jsonqt::qstrVal(*nextVal) : QString();
                if (!validCollectionKind(kind) || response.size() != expectedSize || !rawItems->is_array()
                    || rawItems->empty() || rawItems->size() > 5000
                    || (nextVal && (!nextVal->is_string() || nextToken.isEmpty() || nextToken.toUtf8().size() > 256))
                    || (dynamicVal && !dynamicVal->is_boolean()))
                    return reply(Json{{"error", "Extension returned an invalid catalogue queue outcome."}});
                for (const auto &entry : *rawItems) {
                    Track parsed;
                    if (!entry.is_object() || !parseExtensionTrackObject(selection.session.extension, entry, parsed))
                        return reply(Json{{"error", "Extension returned an invalid catalogue queue outcome."}});
                }
                Json out = {{"queue", jsonqt::jstr(expected)}, {"items", *rawItems}};
                appendCollectionKind(out, response);
                if (nextVal) out["next"] = jsonqt::jstr(nextToken);
                if (dynamicVal) out["is_dynamic"] = dynamicVal->get<bool>();
                return reply(std::move(out));
            }
            if (response.size() != 4 || !singlePlayable)
                return reply(Json{{"error", "Extension returned an invalid catalogue queue outcome."}});
            reply(Json{{"queue", jsonqt::jstr(expected)}});
        });
}

std::optional<QVector<ExtensionCatalogue::Item>>
ExtensionHost::resolveDirectCatalogueItems(const ExtensionCatalogue::DirectActionSelection &selection)
{
    using namespace ExtensionCatalogue;
    const auto route = d->catalogueRoutes.value(selection.route);
    if (!route || !route->session || *route->session != selection.session || !selection.serial
        || selection.detail != (route->detailSerial != 0)
        || (selection.detail ? route->detailSerial : route->pageSerial) != selection.serial
        || selection.items.isEmpty()) return {};
    const auto &checked = selection.detail ? route->detail : route->page;
    auto *entry = d->find(selection.session.extension);
    if (!checked || !d->serviceAdmission(entry, selection.session.connection, capability).isEmpty()
        || entry->generation != selection.session.processGeneration
        || entry->approval.fingerprint != selection.session.fingerprint) return {};

    const auto approval = readApproval(QString::fromStdString(d->settings.setting(approvalKey(selection.session.extension).toStdString())));
    const auto liveGrants = grantFor(entry->manifest, approval);
    if (!entry->manifest.status.granted.contains(u"media.resolve"_s) || !liveGrants.contains(u"media.resolve"_s))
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
            if (!page || !selectedItem.row || *selectedItem.row < 0 || *selectedItem.row >= page->items.size())
                return nullptr;
            const auto &it = page->items.at(*selectedItem.row);
            return matchesSelected(it, selectedItem) ? &it : nullptr;
        }
        if (!selectedItem.row) {
            const auto *rootItem = std::get_if<Item>(&checked->content);
            return (rootItem && matchesSelected(*rootItem, selectedItem)) ? rootItem : nullptr;
        }
        if (*selectedItem.row < 0 || *selectedItem.row >= checked->detailItems.size())
            return nullptr;
        const auto &child = checked->detailItems.at(*selectedItem.row);
        return matchesSelected(child, selectedItem) ? &child : nullptr;
    };

    QVector<Item> items;
    items.reserve(selection.items.size());
    for (const auto &selected : selection.items) {
        const auto *found = resolveEntry(selected);
        if (!found) return {};
        items.append(*found);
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
    if (!items || items->isEmpty() || !entry)
        return reply(Json{{"error", "Catalogue item is stale or unavailable."}});
    const auto approval = readApproval(QString::fromStdString(d->settings.setting(approvalKey(selection.session.extension).toStdString())));
    const auto liveGrants = grantFor(entry->manifest, approval);
    if (!entry->manifest.status.granted.contains(u"actions"_s) || !liveGrants.contains(u"actions"_s))
        return reply(Json{{"error", "Extension action capability is not granted."}});
    const auto &actions = entry->manifest.status.actions;
    const auto declared = std::ranges::find(actions, selection.action, &ExtensionAction::id);
    if (declared == actions.end() || !declared->catalogue)
        return reply(Json{{"error", "Catalogue action is unavailable."}});

    const auto &ref = selection.items.first().subject;
    const auto &subjectItem = items->first();
    Json binding = {{"action", jsonqt::jstr(declared->id)},
                    {"route_serial", static_cast<qint64>(selection.serial)},
                    {"subject", Json{{"service", jsonqt::jstr(ref.service)},
                                     {"item", jsonqt::jstr(ref.item)},
                                     {"key", jsonqt::jstr(ref.key)}}}};
    auto params = selection.session.connection.toJson();
    for (auto it = binding.begin(); it != binding.end(); ++it) params[it.key()] = it.value();
    params["input"] = Json::object();
    params["outcome"] = jsonqt::jstr(declared->catalogue->outcome);
    const bool singlePlayable = subjectItem.isDeliverable();
    d->request(selection.session.extension, u"actions.invoke"_s, params,
        [this, selection, binding, expected = declared->catalogue->outcome, singlePlayable, reply](Async::Result<Json> result) {
            if (!result.ok()) {
                const bool authError = result.error.code == u"needs_sign_in"_s || result.error.code == u"auth_expired"_s;
                if (authError && d->sameCatalogueActionContext(selection.route, selection.session, selection.serial, selection.detail))
                    return reply(Json{{"error", "Sign-in required. Open Accounts and activity to connect or sign in."}});
                if (!resolveDirectCatalogueItems(selection))
                    return reply(Json{{"error", "Catalogue action is stale or unavailable."}});
                return reply(Json{{"error", "Catalogue action did not complete."}});
            }
            if (!resolveDirectCatalogueItems(selection))
                return reply(Json{{"error", "Catalogue action is stale or unavailable."}});
            const auto &response = *result.value;
            const Json *respBinding = jsonqt::findField(response, "binding");
            if (!respBinding || *respBinding != binding || jsonqt::qstr(response, "kind") != expected)
                return reply(Json{{"error", "Extension returned a mismatched catalogue action outcome."}});
            if (expected == u"message"_s) {
                const Json *message = jsonqt::findField(response, "text");
                if (!message || !message->is_string() || message->get_ref<const std::string &>().size() > 1024 || response.size() != 5)
                    return reply(Json{{"error", "Extension returned an invalid catalogue action message."}});
                return reply(Json{{"message", jsonqt::jstr(plainText(jsonqt::qstrVal(*message)))}});
            }
            if (const Json *rawItems = jsonqt::findField(response, "items")) {
                const Json *nextVal = jsonqt::findField(response, "next");
                const Json *dynamicVal = jsonqt::findField(response, "is_dynamic");
                const Json *kind = jsonqt::findField(response, "collection_kind");
                const size_t expectedSize = 5u + (nextVal != nullptr) + (dynamicVal != nullptr) + (kind != nullptr);
                const QString nextToken = nextVal ? jsonqt::qstrVal(*nextVal) : QString();
                if (!validCollectionKind(kind) || response.size() != expectedSize || !rawItems->is_array()
                    || rawItems->empty() || rawItems->size() > 5000
                    || (nextVal && (!nextVal->is_string() || nextToken.isEmpty() || nextToken.toUtf8().size() > 256))
                    || (dynamicVal && !dynamicVal->is_boolean()))
                    return reply(Json{{"error", "Extension returned an invalid catalogue queue outcome."}});
                for (const auto &entryObj : *rawItems) {
                    Track parsed;
                    if (!entryObj.is_object() || !parseExtensionTrackObject(selection.session.extension, entryObj, parsed))
                        return reply(Json{{"error", "Extension returned an invalid catalogue queue outcome."}});
                }
                Json out = {{"queue", jsonqt::jstr(expected)}, {"items", *rawItems}};
                appendCollectionKind(out, response);
                if (nextVal) out["next"] = jsonqt::jstr(nextToken);
                if (dynamicVal) out["is_dynamic"] = dynamicVal->get<bool>();
                return reply(std::move(out));
            }
            if (response.size() != 4 || !singlePlayable)
                return reply(Json{{"error", "Extension returned an invalid catalogue queue outcome."}});
            reply(Json{{"queue", jsonqt::jstr(expected)}});
        });
}

void ExtensionHost::closeCatalogueDetail(QString route)
{
    if (const auto active = d->catalogueRoutes.value(route)) d->closeCatalogueDetail(*active);
}
void ExtensionHost::requestCatalogueArtwork(ExtensionArtwork::RouteRequest request)
{
    d->requestCatalogueArtwork(std::move(request));
}
void ExtensionHost::closeCatalogueRoute(QString route) { d->closeCatalogueRoute(route); }
ExtensionCatalogue::Cursor ExtensionHost::forkCatalogueCursor(CatalogueOwner &newOwner, QString fromRoute, bool detail,
                                                              ExtensionCatalogue::Cursor cursor)
{
    using namespace ExtensionCatalogue;
    Q_ASSERT(std::this_thread::get_id() == d->ownerThread);
    if (cursor.isEmpty()) return {};
    const auto route = d->catalogueRoutes.value(fromRoute);
    if (!route) return {};
    const CatalogueOwner *srcKey = detail ? &route->detailOwner : &route->pageOwner;
    const auto src = d->catalogue.find(srcKey);
    if (src == d->catalogue.end() || src->cursor != cursor || src->wireCursor.isEmpty()) return {};
    const auto session = src->session;
    const auto method = src->method;
    const auto params = src->params;
    const auto wireCursor = src->wireCursor;
    auto pagination = src->pagination;
    const auto &checked = detail ? route->detail : route->page;
    if (checked && checked->session == session) {
        if (detail && checked->detailNext == cursor) pagination.forkQueue(checked->detailItems);
        else if (!detail) {
            const auto &page = std::get<Page>(checked->content);
            if (page.next == cursor) pagination.forkQueue(page.items);
        }
    }
    const auto detailKind = src->detailKind;
    d->abandonCatalogue(&newOwner, u"stale_navigation"_s);
    if (d->catalogue.size() >= Wire::maxNavigations) return {};
    const auto forked = QString::fromStdString(muzaiten::native::randomUuidV4());
    d->bindCatalogueOwnerHook(newOwner);
    d->catalogue.insert(&newOwner, {session, ++d->nextNavigation, &newOwner, newOwner.aliveToken(),
                                    method, params, forked, wireCursor, {}, {}, pagination, detailKind, {}});
    return forked;
}
ExtensionCatalogue::Cursor ExtensionHost::seedDetailContinuationCursor(CatalogueOwner &newOwner,
                                                                       const ExtensionCatalogue::Session &session,
                                                                       const ExtensionCatalogue::Reference &detailRef,
                                                                       ExtensionCatalogue::SubjectKind detailKind,
                                                                       int limit, const QString &wireCursor,
                                                                       const Json &outcome)
{
    using namespace ExtensionCatalogue;
    Q_ASSERT(std::this_thread::get_id() == d->ownerThread);
    if (wireCursor.isEmpty() || wireCursor.toUtf8().size() > 256) return {};
    auto wire = Wire::encode(Detail{detailRef, detailKind, {}, std::clamp(limit, 1, 200)}, session.connection);
    if (!wire) return {};
    d->abandonCatalogue(&newOwner, u"stale_navigation"_s);
    if (d->catalogue.size() >= Wire::maxNavigations) return {};
    const auto seeded = QString::fromStdString(muzaiten::native::randomUuidV4());
    d->bindCatalogueOwnerHook(newOwner);
    Wire::Pagination pagination;
    pagination.cursors.insert(wireCursor);
    if (jsonqt::qstr(outcome, "collection_kind") == u"finite"_s && !jsonqt::boolField(outcome, "is_dynamic", false)
        && jsonqt::qstr(outcome, "next") == wireCursor) {
        if (const auto playable = serviceRouting()->playableServiceItem(session.extension.toStdString()))
            pagination.seedQueue(jsonqt::fieldArray(outcome, "items"), *playable);
    }
    d->catalogue.insert(&newOwner, {session, ++d->nextNavigation, &newOwner, newOwner.aliveToken(),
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

void ExtensionHost::requestPlaybackArtwork(QString handle, std::optional<ExtensionArtwork::CachedRendition> cached)
{
    d->requestPlaybackArtwork(handle, std::move(cached));
}


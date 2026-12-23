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

bool validListingField(const QString &listing)
{
    if (listing.isEmpty()) return true;
    if (listing.toUtf8().size() > 512 || !listing.isValidUtf16()
        || listing.contains(QChar::Null) || listing.contains(QStringLiteral("://"))) {
        return false;
    }
    for (const QChar c : listing) {
        if (c.category() == QChar::Other_Control) return false;
    }
    return true;
}

bool validBoundedToken(const QString &text, qsizetype maxUtf8Bytes)
{
    if (text.toUtf8().size() > maxUtf8Bytes || !text.isValidUtf16() || text.contains(QChar::Null))
        return false;
    for (const QChar c : text) {
        if (c.category() == QChar::Other_Control) return false;
    }
    return true;
}

bool parseRadioPageObject(const QString &extensionId, const ServiceRoutingTable *routing,
                          const Json &reply, ExtensionRadioPage &out)
{
    if (!reply.is_object()) return false;
    out.sessionId = jsonqt::qstr(reply, "session_id");
    if (out.sessionId.isEmpty() || out.sessionId.toUtf8().size() > 512) {
        return false;
    }
    out.title = plainText(jsonqt::qstr(reply, "title"));
    out.nextCursor = jsonqt::qstr(reply, "next_cursor");
    if (!validBoundedToken(out.nextCursor, 4096)) {
        return false;
    }
    const Json *tracksPtr = jsonqt::findField(reply, "tracks");
    if (!tracksPtr || !tracksPtr->is_array()) {
        return false;
    }
    if (tracksPtr->size() > 500) {
        return false;
    }
    const auto binding = ExtensionConnectionRef::read(reply);
    out.accountPin = binding ? binding->id : QString{};
    out.tracks.reserve(static_cast<qsizetype>(tracksPtr->size()));
    for (const auto &obj : *tracksPtr) {
        Track track;
        if (!parseExtensionTrackObject(extensionId, obj, track)) {
            return false;
        }
        const QString item = jsonqt::qstr(obj, "item");
        const QString scope = jsonqt::qstr(obj, "scope").trimmed();
        const QString service = jsonqt::qstr(obj, "service").trimmed();
        const QString listing = jsonqt::qstr(obj, "listing").trimmed();
        if (!validListingField(listing)) {
            return false;
        }
        if (!listing.isEmpty()) track.extensionListingId = listing.toStdString();
        applyEffectiveActionItemScope(track, routing, extensionId.toStdString(), out.accountPin.toStdString(),
                                      scope.toStdString(), service.toStdString(), item.toStdString(), listing.toStdString());
        out.tracks.append(std::move(track));
    }
    if (const Json *chipsPtr = jsonqt::findField(reply, "chips")) {
        if (!chipsPtr->is_array()) {
            return false;
        }
        if (chipsPtr->size() > 32) {
            return false;
        }
        for (const auto &obj : *chipsPtr) {
            const QString chipId = jsonqt::qstr(obj, "id");
            const QString label = plainText(jsonqt::qstr(obj, "label"));
            if (chipId.isEmpty() || chipId.toUtf8().size() > 512 || label.isEmpty() || label.size() > 80) {
                return false;
            }
            out.chips.append({chipId, label, jsonqt::boolField(obj, "active", false)});
        }
    }
    return true;
}

static bool validPlaylistCursor(const Json *cursor)
{
    return cursor == nullptr || cursor->is_null()
        || (cursor->is_string() && !jsonqt::qstrVal(*cursor).isEmpty() && validBoundedToken(jsonqt::qstrVal(*cursor), 4096));
}
} // namespace
using namespace Qt::StringLiterals;

namespace muzaiten::extension_host_detail {

bool parseExtensionTrackObject(const QString &extensionId, const Json &object, Track &out)
{
    if (!object.is_object()) return false;
    const QString item = jsonqt::qstr(object, "item");
    out.title = plainText(jsonqt::qstr(object, "title")).toStdString();
    if (item.isEmpty() || item.toUtf8().size() > 512 || item.contains(QChar::Null) || out.title.empty()) {
        return false;
    }
    out.path = MediaRef{extensionId.toStdString(), item.toStdString()}.toUri();
    out.artistName = plainText(jsonqt::qstr(object, "artist")).toStdString();
    out.albumArtistName = plainText(jsonqt::qstr(object, "album_artist")).toStdString();
    out.albumTitle = plainText(jsonqt::qstr(object, "album")).toStdString();
    out.date = plainText(jsonqt::qstr(object, "date")).toStdString();
    out.codec = plainText(jsonqt::qstr(object, "codec")).toStdString();
    out.durationMs = std::max<qint64>(0, jsonqt::int64Field(object, "duration_ms", 0));
    out.trackNumber = std::max(0, jsonqt::intField(object, "track_number", 0));
    out.discNumber = std::max(0, jsonqt::intField(object, "disc_number", 0));
    out.sampleRateHz = std::max(0, jsonqt::intField(object, "sample_rate_hz", 0));
    out.bitDepth = std::max(0, jsonqt::intField(object, "bit_depth", 0));
    out.channels = std::max(0, jsonqt::intField(object, "channels", 0));
    if (const Json *artVal = jsonqt::findField(object, "artwork"); artVal && !artVal->is_null()) {
        if (const auto parsed = ExtensionArtworkDescriptor::parse(*artVal)) {
            out.extensionArtworkRef = parsed->ref.toStdString();
            out.extensionArtworkSha256 = parsed->sha256Hex().toStdString();
            out.extensionArtworkWidth = parsed->width.value_or(0);
            out.extensionArtworkHeight = parsed->height.value_or(0);
            out.extensionArtworkProvisional = parsed->provisional;
        }
    }
    const QString likeStatus = plainText(jsonqt::qstr(object, "like_status")).toLower();
    if (likeStatus == QLatin1String("like") || likeStatus == QLatin1String("dislike")
        || likeStatus == QLatin1String("indifferent")) {
        out.extensionLikeStatus = likeStatus.toStdString();
    }
    const QString albumKey = plainText(jsonqt::qstr(object, "album_key"));
    if (!albumKey.isEmpty() && albumKey.size() <= 512) out.extensionAlbumKey = albumKey.toStdString();
    const QString artistKey = plainText(jsonqt::qstr(object, "artist_key"));
    if (!artistKey.isEmpty() && artistKey.size() <= 512) out.extensionArtistKey = artistKey.toStdString();
    const QString isrc = plainText(jsonqt::qstr(object, "isrc"));
    if (!isrc.isEmpty() && isrc.size() <= 32 && !isrc.contains(QLatin1String("://")))
        out.isrc = isrc.toStdString();
    return true;
}

} // namespace muzaiten::extension_host_detail

bool ExtensionHost::Impl::registerLease(const MediaLease &lease)
{
    if (shuttingDown || lease.extensionId.empty() || lease.leaseId.empty()) return false;
    const QString extIdQ = QString::fromStdString(lease.extensionId);
    const QString leaseIdQ = QString::fromStdString(lease.leaseId);
    const QString connIdQ = QString::fromStdString(lease.connectionId);
    auto *entry = find(extIdQ);
    if (!entry || !live(*entry, lease.processGeneration) || entry->removing || entry->opening) return false;
    if (entry->manifest.status.granted.contains(QStringLiteral("connections"))) {
        if (!entry->binding || entry->binding->id != connIdQ
            || entry->binding->generation != lease.connectionGeneration)
            return false;
    }
    const auto existing = entry->leases.constFind(leaseIdQ);
    if (existing != entry->leases.cend()) {
        if (existing->processGeneration == lease.processGeneration
            && (existing->occurrenceId != lease.occurrenceId
                || existing->connectionId != lease.connectionId
                || existing->connectionGeneration != lease.connectionGeneration))
            return false;
    } else if (lease.speculative
               && entry->leases.size() + std::ranges::count(entry->pendingLeaseResolves, connIdQ)
                   >= entry->manifest.status.streamingCapacity.peakLiveLeases) {
        return false;
    }
    entry->leases.insert(leaseIdQ, lease);
    entry->idleSince = now();
    syncMaintenanceTimer();
    return true;
}

std::optional<quint64> ExtensionHost::Impl::beginRead(const PlayableSource &source, bool speculative)
{
    const QString extIdQ = QString::fromStdString(source.extensionId);
    const QString connIdQ = QString::fromStdString(source.connectionId);
    const QString leaseIdQ = QString::fromStdString(source.lease.leaseId);
    auto *entry = find(extIdQ);
    if (!entry || !live(*entry, source.processGeneration) || entry->removing) return std::nullopt;
    if (speculative) {
        const auto &cap = entry->manifest.status.streamingCapacity;
        if (entry->readCount(connIdQ) >= cap.concurrentReads) return std::nullopt;
        if (source.lease.valid() && !entry->leases.contains(leaseIdQ)) return std::nullopt;
        if (entry->readCount(connIdQ, true) >= cap.concurrentReads - 1)
            return std::nullopt;
    }
    const auto token = ++nextRequest;
    entry->readReservations.insert(token, {connIdQ, QString::fromStdString(source.queueOccurrenceId),
        leaseIdQ, source.processGeneration, speculative});
    return token;
}

void ExtensionHost::Impl::endRead(const QString &extensionId, quint64 reservation)
{
    if (auto *entry = find(extensionId)) entry->readReservations.remove(reservation);
    scheduleAutoUpdate();
}

void ExtensionHost::Impl::sendLeaseRelease(Entry &entry, const MediaLease &lease)
{
    if (!entry.process || !entry.process->ready() || !entry.manifest.status.granted.contains(QStringLiteral("lease")))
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
    entry.process->request(reqId, QStringLiteral("lease.release"), params, 2000, [](Async::Result<Json>) {}, 0, lease.speculative);
}

void ExtensionHost::Impl::releaseLease(const MediaLease &lease)
{
    if (lease.extensionId.empty() || lease.leaseId.empty()) return;
    auto *entry = find(QString::fromStdString(lease.extensionId));
    if (!entry) return;
    const bool scopedConnections = entry->manifest.status.granted.contains(QStringLiteral("connections"));
    const QString leaseIdQ = QString::fromStdString(lease.leaseId);
    const QString connIdQ = QString::fromStdString(lease.connectionId);
    const auto it = entry->leases.find(leaseIdQ);
    if (it != entry->leases.end() && it->processGeneration == lease.processGeneration) {
        if (it->occurrenceId != lease.occurrenceId) return;
        if (scopedConnections
            && (it->connectionId != lease.connectionId || it->connectionGeneration != lease.connectionGeneration))
            return;
        entry->leases.erase(it);
        scheduleAutoUpdate();
    }
    if (!entry->enabled && !shuttingDown) return;
    if (scopedConnections) {
        if (!entry->binding || entry->binding->id != connIdQ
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
    const QString extId = QString::fromStdString(lease.extensionId);
    const QString leaseId = QString::fromStdString(lease.leaseId);
    const QString connId = QString::fromStdString(lease.connectionId);
    auto *entry = find(extId);
    if (shuttingDown || !entry || !live(*entry, lease.processGeneration) || entry->removing || entry->opening
        || !entry->manifest.status.granted.contains(QStringLiteral("lease"))) {
        return failCheck("lease_unavailable");
    }
    const auto held = entry->leases.constFind(leaseId);
    if (held == entry->leases.cend() || held->processGeneration != lease.processGeneration
        || held->occurrenceId != lease.occurrenceId) {
        return failCheck("lease_unavailable");
    }
    if (entry->manifest.status.granted.contains(QStringLiteral("connections"))) {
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
    requests.insert(reqId, extId);
    entry->idleSince = now();
    const quint64 generation = lease.processGeneration;
    entry->process->request(reqId, QStringLiteral("lease.check"), params, 4000,
        [this, reqId, extId, leaseId, generation, done = std::move(done)](Async::Result<Json> reply) mutable {
            requests.remove(reqId);
            auto *current = find(extId);
            if (!reply.ok()) {
                if (current && current->generation == generation) current->leases.remove(leaseId);
                if (done) done({reqId, 0, Async::Status::Failed, {},
                                {reply.error.code.empty() ? std::string("lease_unavailable") : reply.error.code,
                                 "Extension playback lease is unavailable"}});
                return;
            }
            qint64 expiresAtMs = 0;
            const Json *expiresField = jsonqt::findField(*reply.value, "expires_at_ms");
            const bool validExpiry = expiresField && extensionPositiveInteger(*expiresField, expiresAtMs)
                && expiresAtMs > now() + 30000;
            if (!current || !live(*current, generation) || !current->leases.contains(leaseId) || !validExpiry) {
                if (current && current->generation == generation) current->leases.remove(leaseId);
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

void ExtensionHost::Impl::invalidateLeases(Entry &entry, const QString &leaseId, const QString &reason,
                      const QString &connectionId)
{
    const QString id = entry.manifest.status.id;
    if (leaseId.isEmpty()) {
        const bool hadLeases = !entry.leases.isEmpty();
        entry.leases.clear();
        if (hadLeases || reason == QStringLiteral("extension_disabled")
            || reason == QStringLiteral("signed_out")
            || reason == QStringLiteral("connection_removed")
            || reason == QStringLiteral("connection_replaced")
            || reason == QStringLiteral("extension_exited")) {
            mediaResolver.notifyLeaseInvalidated(id, connectionId, {}, reason);
        }
        return;
    }
    entry.leases.remove(leaseId);
    mediaResolver.notifyLeaseInvalidated(id, connectionId, leaseId, reason);
}

bool ExtensionHost::Impl::libraryRequestBinding(const Entry &entry, quint64 generation, const Json &params,
                           const QString &capability, std::optional<ExtensionConnectionRef> &scopedOut,
                           QString &errorOut) const
{
    if (!entry.manifest.status.granted.contains(capability)) {
        errorOut = QStringLiteral("capability_denied");
        return false;
    }
    const auto approved = readApproval(QString::fromStdString(settings.setting(approvalKey(entry.manifest.status.id).toStdString())));
    if (!grantFor(entry.manifest, approved).contains(capability)) {
        errorOut = QStringLiteral("capability_denied");
        return false;
    }
    if (shuttingDown || !live(entry, generation) || entry.opening || entry.removing || entry.blocked) {
        errorOut = QStringLiteral("extension_unavailable");
        return false;
    }
    if (entry.manifest.status.granted.contains(QStringLiteral("connections"))) {
        const auto ref = ExtensionConnectionRef::read(params);
        const auto *row = currentConnection(entry);
        if (!ref || entry.binding != ref || !row || row->status.ref != ref
            || row->fingerprint != approved.fingerprint) {
            errorOut = QStringLiteral("stale_connection");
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
    const QString cachedPrefix = QStringLiteral("ext-owner|0|") + entry.manifest.status.id + QLatin1Char('|');
    {
        std::scoped_lock lock(publicCache->mutex);
        for (const auto &[key, _] : entry.publicProvenance)
            publicCache->checkedByOwnerKey.remove(QString::fromStdString(key.cacheKey()));
        publicCache->cachedOrder.removeIf([&](const QString &key) {
            if (!key.startsWith(cachedPrefix)) return false;
            publicCache->cachedByOwnerKey.remove(key);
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
        QStringList ownerKeys;
        if (const auto ref = MediaRef::fromUri(track.path); ref && !ref->extensionId.empty() && !ref->item.empty()) {
            ownerKeys.append(QString::fromStdString(ExtensionTrackOwnerKey{
                ref->toUri(), ExtensionCatalogue::ObservationScope::Public, ref->extensionId, {}}.cacheKey()));
        }
        if (routing && track.extensionListing && !track.extensionListing->accountScoped
            && !track.extensionListing->service.empty() && !track.extensionListing->key.empty()) {
            for (const auto &prov : routing->eligibleProviders(track.extensionListing->service)) {
                const std::string uri = MediaRef{prov.id, track.extensionListing->key}.toUri();
                const QString key = QString::fromStdString(ExtensionTrackOwnerKey{
                    uri, ExtensionCatalogue::ObservationScope::Public, prov.id, {}}.cacheKey());
                if (!ownerKeys.contains(key)) ownerKeys.append(key);
            }
        }
        if (ownerKeys.isEmpty()) return std::nullopt;
        PublicExtensionMetadata out;
        std::scoped_lock lock(state->mutex);
        const auto merge = [&](const QHash<QString, PublicExtensionMetadata> &map) {
            for (const QString &key : ownerKeys) {
                if (const auto it = map.constFind(key); it != map.cend()) {
                    if (out.title.empty() && !it->title.empty()) out.title = it->title;
                    if (out.durationMs <= 0 && it->durationMs > 0) out.durationMs = it->durationMs;
                    out.found |= it->found;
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

void ExtensionHost::Impl::requestLibraryRead(Entry &entry, quint64 generation, const Json &params,
                        const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
                        ExtensionProcess::IncomingReply reply)
{
    std::optional<ExtensionConnectionRef> scoped;
    QString err;
    if (!libraryRequestBinding(entry, generation, params, QStringLiteral("library.read"), scoped, err)) {
        reply({}, err);
        return;
    }
    if (!hasCatalogueOwner()) {
        reply({}, QStringLiteral("storage_unavailable"));
        return;
    }
    const auto approved = readApproval(QString::fromStdString(settings.setting(approvalKey(entry.manifest.status.id).toStdString())));
    const bool allowFileLocators = entry.manifest.status.granted.contains(QStringLiteral("library.files"))
        && grantFor(entry.manifest, approved).contains(QStringLiteral("library.files"));
    auto parsed = ExtensionLibrary::parseReadRequest(params, allowFileLocators);
    if (!parsed) {
        reply({}, parsed.error());
        return;
    }
    if (libraryRead && !libraryRead->removed()) {
        reply({}, u"extension_busy"_s);
        return;
    }
    ExtensionLibrary::ReadPosition position;
    const QString connId = scoped ? scoped->id : QString{};
    const qint64 connGen = scoped ? scoped->generation : 0;
    if (!parsed->cursor.isEmpty()) {
        const auto state = entry.libraryCursors.take(parsed->cursor);
        entry.libraryCursorOrder.removeAll(parsed->cursor);
        if (state.processGeneration != generation || state.connectionId != connId
            || state.connectionGeneration != connGen || state.queryDigest != parsed->queryDigest) {
            reply({}, QStringLiteral("stale_cursor"));
            return;
        }
        position = state.position;
    }
    QVector<Track> liveQueue;
    if (parsed->query == ExtensionLibrary::ReadRequest::Query::QueueOccurrences && queueBridge.currentQueue)
        liveQueue = queueBridge.currentQueue();

    const auto corePath = catalogueOwner->ratingCorePath();
    const auto routing = q->serviceRouting();
    const auto publicLookup = makePublicCacheLookup(routing);
    const QString id = entry.manifest.status.id;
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
                reply({}, QStringLiteral("stale_connection"));
                return;
            }
            if (!result) {
                reply({}, result.error());
                return;
            }
            Json response = scoped ? scoped->toJson() : Json::object();
            response["revision"] = static_cast<qint64>(result->revision);
            response["items"] = std::move(result->items);
            if (result->hasMore) {
                const QString cursor = QString::fromStdString(muzaiten::native::randomUuidV4());
                while (current->libraryCursorOrder.size() >= ExtensionLibrary::maxCursorsPerExtension) {
                    const QString evicted = current->libraryCursorOrder.takeFirst();
                    current->libraryCursors.remove(evicted);
                }
                current->libraryCursors.insert(cursor, {generation, connId, connGen, queryDigest, result->next});
                current->libraryCursorOrder.append(cursor);
                response["next"] = jsonqt::jstr(cursor);
            } else {
                response["next"] = nullptr;
            }
            current->idleSince = now();
            reply(std::move(response), {});
        });
}

void ExtensionHost::Impl::requestLibraryCommand(Entry &entry, quint64 generation, const Json &params,
                           const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
                           ExtensionProcess::IncomingReply reply)
{
    std::optional<ExtensionConnectionRef> scoped;
    QString err;
    if (!libraryRequestBinding(entry, generation, params, QStringLiteral("library.command"), scoped, err)) {
        reply({}, err);
        return;
    }
    if (!hasCatalogueOwner()) {
        reply({}, QStringLiteral("storage_unavailable"));
        return;
    }
    const QString id = entry.manifest.status.id;
    const QString connId = scoped ? scoped->id : QString{};
    auto parsed = ExtensionLibrary::parseCommandRequest(id, connId, params, entry.manifest.status.services);
    if (!parsed) {
        reply({}, parsed.error());
        return;
    }
    entry.idleSince = now();
    auto command = std::move(parsed->coreCommand);
    const bool playNext = parsed->playNext;
    muzaiten::domain::DomainCoordinator::QueueProjection project;
    if (parsed->commandName == u"enqueue"_s && queueBridge.beginEnqueue)
        project = queueBridge.beginEnqueue(playNext);
    const auto submitted = catalogueOwner->submit(alive.token(), std::move(command),
        [this, id, generation, scoped, parsed = std::move(*parsed), incoming, reply]
        (muzaiten::domain::CoreResult<muzaiten::domain::CoreCommandOutcome> result) mutable {
            if (!incoming->active()) return;
            auto *current = find(id);
            if (!current || !live(*current, generation)
                || (scoped && (current->binding != scoped || current->opening || current->removing))) {
                reply({}, u"stale_connection"_s);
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

Async::RequestId ExtensionHost::invokeAction(const QString &id, const QString &action, const Json &input,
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
    return d->request(id, QStringLiteral("actions.invoke"), Json{{"action", jsonqt::jstr(action)}, {"input", input}},
        [id, routing, done = std::move(done)](Async::Result<Json> reply) mutable {
            Async::Result<ActionResult> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ActionResult actionResult;
                actionResult.kind = jsonqt::qstr(*reply.value, "kind");
                bool valid = true;
                if (actionResult.kind == QStringLiteral("message"))
                    actionResult.message = plainText(jsonqt::qstr(*reply.value, "text"));
                else if (actionResult.kind == QStringLiteral("enqueue") || actionResult.kind == QStringLiteral("play-next") || actionResult.kind == QStringLiteral("play-now")) {
                    const Json *itemsPtr = jsonqt::findField(*reply.value, "items");
                    valid = itemsPtr && itemsPtr->is_array() && itemsPtr->size() <= 5000;
                    const std::string connId = muzaiten::native::getString(*reply.value, "connection");
                    const std::string idStd = id.toStdString();
                    if (valid) {
                        for (const auto &object : *itemsPtr) {
                            if (!object.is_object()) { valid = false; break; }
                            const QString item = jsonqt::qstr(object, "item");
                            Track track;
                            track.title = plainText(jsonqt::qstr(object, "title")).toStdString();
                            if (item.isEmpty() || item.toUtf8().size() > 512 || item.contains(QChar::Null) || track.title.empty()) { valid = false; break; }
                            track.path = MediaRef{idStd, item.toStdString()}.toUri();
                            track.artistName = plainText(jsonqt::qstr(object, "artist")).toStdString();
                            track.albumArtistName = plainText(jsonqt::qstr(object, "album_artist")).toStdString();
                            track.albumTitle = plainText(jsonqt::qstr(object, "album")).toStdString();
                            track.date = plainText(jsonqt::qstr(object, "date")).toStdString();
                            track.codec = plainText(jsonqt::qstr(object, "codec")).toStdString();
                            track.durationMs = std::max<qint64>(0, jsonqt::int64Field(object, "duration_ms", 0));
                            track.trackNumber = std::max(0, jsonqt::intField(object, "track_number", 0));
                            track.discNumber = std::max(0, jsonqt::intField(object, "disc_number", 0));
                            track.sampleRateHz = std::max(0, jsonqt::intField(object, "sample_rate_hz", 0));
                            track.bitDepth = std::max(0, jsonqt::intField(object, "bit_depth", 0));
                            track.channels = std::max(0, jsonqt::intField(object, "channels", 0));
                            const QString scope = jsonqt::qstr(object, "scope").trimmed();
                            const QString service = jsonqt::qstr(object, "service").trimmed();
                            const QString listing = jsonqt::qstr(object, "listing").trimmed();
                            if (!validListingField(listing)) { valid = false; break; }
                            if (!listing.isEmpty()) track.extensionListingId = listing.toStdString();
                            applyEffectiveActionItemScope(track, routing.get(), idStd, connId,
                                                          scope.toStdString(), service.toStdString(),
                                                          item.toStdString(), listing.toStdString());
                            const QString likeStatus = plainText(jsonqt::qstr(object, "like_status")).toLower();
                            if (likeStatus == QLatin1String("like") || likeStatus == QLatin1String("dislike")
                                || likeStatus == QLatin1String("indifferent")) {
                                track.extensionLikeStatus = likeStatus.toStdString();
                            }
                            const QString albumKey = plainText(jsonqt::qstr(object, "album_key"));
                            if (!albumKey.isEmpty() && albumKey.size() <= 512) track.extensionAlbumKey = albumKey.toStdString();
                            const QString artistKey = plainText(jsonqt::qstr(object, "artist_key"));
                            if (!artistKey.isEmpty() && artistKey.size() <= 512) track.extensionArtistKey = artistKey.toStdString();
                            const QString isrc = plainText(jsonqt::qstr(object, "isrc"));
                            if (!isrc.isEmpty() && isrc.size() <= 32 && !isrc.contains(QLatin1String("://")))
                                track.isrc = isrc.toStdString();
                            if (const Json *artVal = jsonqt::findField(object, "artwork");
                                artVal && !artVal->is_null()) {
                                if (const auto parsed = ExtensionArtworkDescriptor::parse(*artVal)) {
                                    track.extensionArtworkRef = parsed->ref.toStdString();
                                    track.extensionArtworkSha256 = parsed->sha256Hex().toStdString();
                                    track.extensionArtworkWidth = parsed->width.value_or(0);
                                    track.extensionArtworkHeight = parsed->height.value_or(0);
                                    track.extensionArtworkProvisional = parsed->provisional;
                                }
                            }
                            actionResult.tracks.append(std::move(track));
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


Async::RequestId ExtensionHost::listExtensionPlaylists(const QString &id, const QString &cursor,
                                                       std::function<void(Async::Result<ExtensionPlaylistList>)> done,
                                                      const QString &accountPin)
{
    Json params = Json::object();
    if (!cursor.isEmpty()) params["cursor"] = jsonqt::jstr(cursor);
    return d->requestTrackAction(id, QStringLiteral("playlists.list"), std::move(params), accountPin,
        [done = std::move(done)](Async::Result<Json> reply) mutable {
            Async::Result<ExtensionPlaylistList> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                const Json *arrPtr = jsonqt::findField(*reply.value, "playlists");
                bool valid = arrPtr && arrPtr->is_array() && arrPtr->size() <= 500
                    && validPlaylistCursor(jsonqt::findField(*reply.value, "next"));
                QSet<QString> ids;
                ExtensionPlaylistList list;
                list.nextCursor = jsonqt::qstr(*reply.value, "next");
                if (valid) {
                    for (const auto &obj : *arrPtr) {
                        ExtensionPlaylistSummary summary;
                        summary.id = jsonqt::qstr(obj, "id");
                        summary.title = plainText(jsonqt::qstr(obj, "title"));
                        summary.revision = jsonqt::qstr(obj, "revision");
                        summary.itemCount = jsonqt::intField(obj, "item_count", -1);
                        summary.editable = jsonqt::boolField(obj, "editable", false);
                        if (summary.id.trimmed().isEmpty() || summary.id.toUtf8().size() > 512 || summary.title.isEmpty()
                            || summary.id.contains(QChar::Null) || ids.contains(summary.id)) {
                            valid = false;
                            break;
                        }
                        ids.insert(summary.id);
                        list.playlists.append(std::move(summary));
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

Async::RequestId ExtensionHost::readExtensionPlaylist(const QString &id, const QString &playlistId, const QString &cursor,
                                                      std::function<void(Async::Result<ExtensionPlaylistDetail>)> done,
                                                      const QString &accountPin)
{
    Json params = {{"playlist_id", jsonqt::jstr(playlistId)}};
    if (!cursor.isEmpty()) params["cursor"] = jsonqt::jstr(cursor);
    const auto routing = serviceRouting();
    return d->requestTrackAction(id, QStringLiteral("playlists.read"), std::move(params), accountPin,
        [id, playlistId, routing, done = std::move(done)](Async::Result<Json> reply) mutable {
            Async::Result<ExtensionPlaylistDetail> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionPlaylistDetail detail;
                detail.playlistId = jsonqt::qstr(*reply.value, "playlist_id");
                detail.title = plainText(jsonqt::qstr(*reply.value, "title"));
                detail.revision = jsonqt::qstr(*reply.value, "revision");
                detail.editable = jsonqt::boolField(*reply.value, "editable", false);
                detail.complete = jsonqt::boolField(*reply.value, "complete", false);
                detail.collectionKind = jsonqt::qstr(*reply.value, "collection_kind");
                detail.ordering = jsonqt::qstr(*reply.value, "ordering");
                const Json *total = jsonqt::findField(*reply.value, "total_count");
                detail.totalCount = total ? jsonqt::intVal(*total, -1) : -1;
                const Json *orderingsVal = jsonqt::findField(*reply.value, "available_orderings");
                bool orderingsValid = !orderingsVal || orderingsVal->is_null()
                    || (orderingsVal->is_array() && orderingsVal->size() <= 32);
                if (orderingsValid && orderingsVal && orderingsVal->is_array()) {
                    for (const auto &value : *orderingsVal) {
                        const QString s = jsonqt::qstrVal(value);
                        if (!value.is_string() || s.isEmpty() || !validBoundedToken(s, 64)) {
                            orderingsValid = false;
                            break;
                        }
                        detail.availableOrderings.append(s);
                    }
                }
                detail.nextCursor = jsonqt::qstr(*reply.value, "next");
                const Json *itemsVal = jsonqt::findField(*reply.value, "items");
                bool valid = !playlistId.isEmpty() && detail.playlistId == playlistId
                    && !detail.revision.trimmed().isEmpty() && validBoundedToken(detail.revision, 512)
                    && validBoundedToken(detail.collectionKind, 64)
                    && validBoundedToken(detail.ordering, 64)
                    && orderingsValid
                    && validPlaylistCursor(jsonqt::findField(*reply.value, "next"))
                    && (!total || total->is_null() || detail.totalCount >= 0)
                    && itemsVal && itemsVal->is_array() && itemsVal->size() <= 5000;
                QSet<QString> keys;
                const QString connId = jsonqt::qstr(*reply.value, "connection");
                if (valid) {
                    for (const auto &obj : *itemsVal) {
                        if (!obj.is_object()) { valid = false; break; }
                        ExtensionPlaylistItem entry;
                        entry.item = jsonqt::qstr(obj, "item");
                        entry.occurrenceKey = jsonqt::qstr(obj, "occurrence_key");
                        qint64 added = 0;
                        if (const Json *addedVal = jsonqt::findField(obj, "added_at_ms");
                            addedVal && extensionPositiveInteger(*addedVal, added)) {
                            entry.addedAtMs = added;
                        }
                        Json display = obj;
                        if (jsonqt::qstr(display, "title").isEmpty()) display["title"] = jsonqt::jstr(entry.item);
                        if (entry.occurrenceKey.trimmed().isEmpty() || entry.occurrenceKey.contains(QChar::Null)
                            || keys.contains(entry.occurrenceKey) || !parseExtensionTrackObject(id, display, entry.track)) {
                            valid = false;
                            break;
                        }
                        const QString scope = jsonqt::qstr(obj, "scope").trimmed();
                        const QString service = jsonqt::qstr(obj, "service").trimmed();
                        const QString listing = jsonqt::qstr(obj, "listing").trimmed();
                        if (!validListingField(listing)) {
                            valid = false;
                            break;
                        }
                        if (!listing.isEmpty()) entry.track.extensionListingId = listing.toStdString();
                        applyEffectiveActionItemScope(entry.track, routing.get(), id.toStdString(), connId.toStdString(),
                                                      scope.toStdString(), service.toStdString(),
                                                      entry.item.toStdString(), listing.toStdString());
                        entry.track.queueOccurrenceId = entry.occurrenceKey.toStdString();
                        keys.insert(entry.occurrenceKey);
                        detail.items.append(std::move(entry));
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

Async::RequestId ExtensionHost::applyExtensionPlaylistDiff(const QString &id, const QString &playlistId,
                                                           const QString &expectedRevision,
                                                           const QVector<ExtensionPlaylistDiffOp> &ops,
                                                           std::function<void(Async::Result<ExtensionPlaylistApplyResult>)> done,
                                                           const QString &accountPin, bool confirmedReadd)
{
    Json params = Json::object();
    if (confirmedReadd) params["confirm_readd"] = true;
    if (!playlistId.isEmpty()) params["playlist_id"] = jsonqt::jstr(playlistId);
    if (!expectedRevision.isEmpty()) params["expected_revision"] = jsonqt::jstr(expectedRevision);
    Json opsArr = Json::array();
    for (const auto &op : ops) opsArr.push_back(op.toJson());
    params["ops"] = std::move(opsArr);
    return d->requestTrackAction(id, QStringLiteral("playlists.apply_diff"), std::move(params), accountPin,
        [playlistId, done = std::move(done)](Async::Result<Json> reply) mutable {
            Async::Result<ExtensionPlaylistApplyResult> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionPlaylistApplyResult applied;
                applied.playlistId = jsonqt::qstr(*reply.value, "playlist_id");
                applied.revision = jsonqt::qstr(*reply.value, "revision");
                bool valid = !applied.playlistId.isEmpty() && !applied.revision.trimmed().isEmpty()
                    && (playlistId.isEmpty() || playlistId == applied.playlistId);
                QSet<QString> seenKeys;
                if (const Json *keysVal = jsonqt::findField(*reply.value, "occurrence_keys")) {
                    if (!keysVal->is_array()) {
                        valid = false;
                    } else {
                        for (const auto &obj : *keysVal) {
                            const QString item = jsonqt::qstr(obj, "item");
                            const QString occ = jsonqt::qstr(obj, "occurrence_key");
                            if (item.isEmpty() || occ.isEmpty() || seenKeys.contains(occ)) { valid = false; break; }
                            seenKeys.insert(occ);
                            applied.occurrenceKeys.append({item, occ});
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

Async::RequestId ExtensionHost::sendTrackFeedback(const QString &id, const QString &item, const QString &feedback,
                                                  std::function<void(Async::Result<ExtensionTrackFeedbackResult>)> done,
                                                  const QString &connectionId)
{
    Json params = {{"item", jsonqt::jstr(item)}, {"feedback", jsonqt::jstr(feedback)}};
    if (!connectionId.isEmpty()) params["connection"] = jsonqt::jstr(connectionId);
    return d->request(id, QStringLiteral("track.feedback"), params,
        [done = std::move(done)](Async::Result<Json> reply) mutable {
            Async::Result<ExtensionTrackFeedbackResult> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionTrackFeedbackResult fb{
                    jsonqt::qstr(*reply.value, "item"),
                    jsonqt::qstr(*reply.value, "feedback")
                };
                if (!fb.item.isEmpty() && (fb.feedback == QStringLiteral("like")
                    || fb.feedback == QStringLiteral("dislike") || fb.feedback == QStringLiteral("clear"))) {
                    result.value = std::move(fb);
                } else {
                    result.status = Async::Status::Failed;
                    result.error = {"invalid_feedback_reply", "Extension returned an invalid feedback reply"};
                }
            }
            done(std::move(result));
        });
}

bool ExtensionHost::canSendTrackFeedback(const QString &extensionId) const
{
    const auto *entry = d->find(extensionId);
    return entry && entry->enabled
        && entry->manifest.status.granted.contains(QStringLiteral("playlists.write"));
}

bool ExtensionHost::extensionUsesConnections(const QString &extensionId) const
{
    const auto routing = serviceRouting();
    const auto entry = routing->extension(extensionId.toStdString());
    if (!entry) return false;
    // Verified grants determine whether a transport request needs an account binding.
    return routing->observationOwnersReady() ? entry->usesConnections : entry->hasAccountConnections();
}

QString ExtensionHost::activeConnectionId(const QString &extensionId) const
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

void ExtensionHost::notePublicTrackMetadata(const QString &ownerCacheKey, const QString &title, qint64 durationMs)
{
    if (!ownerCacheKey.startsWith(QStringLiteral("ext-owner|0|"))) return;
    if (title.isEmpty() && durationMs <= 0) return;
    constexpr qsizetype kMaxCachedPublicMetadata = 4096;
    std::scoped_lock lock(d->publicCache->mutex);
    if (!d->publicCache->cachedByOwnerKey.contains(ownerCacheKey)) {
        while (d->publicCache->cachedOrder.size() >= kMaxCachedPublicMetadata) {
            d->publicCache->cachedByOwnerKey.remove(d->publicCache->cachedOrder.takeFirst());
        }
        d->publicCache->cachedOrder.append(ownerCacheKey);
    }
    auto &entry = d->publicCache->cachedByOwnerKey[ownerCacheKey];
    const std::string titleStd = title.toStdString();
    if (entry.title.empty() && !titleStd.empty()) entry.title = titleStd;
    if (entry.durationMs <= 0 && durationMs > 0) entry.durationMs = durationMs;
    entry.found = true;
}

ExtensionRadioSeed ExtensionHost::radioSeedFromTrack(const QString &extensionId, const Track &seedTrack,
                                                     const QString &accountPin) const
{
    const std::string extIdStd = extensionId.toStdString();
    const auto routing = serviceRouting();
    const auto extEntry = routing ? routing->extension(extIdStd) : std::nullopt;
    const std::string targetConn = accountPin.isEmpty() && extEntry ? extEntry->activeConnectionId : accountPin.toStdString();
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
        seedTrack, extIdStd, targetConn, allowedConnections,
        core ? &*core : nullptr, routing.get(), d->makePublicCacheLookup(routing));
    const bool isExtensionRow = seedTrack.hasServiceSource() || !seedTrack.extensionListingId.empty();
    ExtensionRadioSeed seed;
    seed.kind = QStringLiteral("track");
    seed.title = QString::fromStdString((!isExtensionRow && display.title.empty()) ? seedTrack.filename : display.title);
    seed.artist = QString::fromStdString(display.artistName.empty() ? display.albumArtistName : display.artistName);
    seed.album = QString::fromStdString(display.albumTitle);
    seed.durationMs = display.durationMs;
    return seed;
}

Async::RequestId ExtensionHost::startExtensionRadio(const QString &id, const ExtensionRadioSeed &seed, const QString &chip,
                                                    std::function<void(Async::Result<ExtensionRadioPage>)> done,
                                                      const QString &accountPin)
{
    Json params = {{"seed", seed.toJson()}};
    if (!chip.isEmpty()) params["chip"] = jsonqt::jstr(chip);
    const auto routing = serviceRouting();
    const auto route = routing->extension(id.toStdString());
    const auto pin = accountPin.isEmpty() && route ? QString::fromStdString(route->activeConnectionId) : accountPin;
    return d->requestTrackAction(id, QStringLiteral("radio.start"), std::move(params), pin,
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

Async::RequestId ExtensionHost::nextExtensionRadio(const QString &id, const QString &sessionId, const QString &cursor,
                                                   std::function<void(Async::Result<ExtensionRadioPage>)> done,
                                                   const QString &accountPin)
{
    Json params = {{"session_id", jsonqt::jstr(sessionId)}, {"cursor", jsonqt::jstr(cursor)}};
    const auto routing = serviceRouting();
    return d->requestTrackAction(id, QStringLiteral("radio.next"), std::move(params), accountPin,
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

Async::RequestId ExtensionHost::tuneExtensionRadio(const QString &id, const QString &sessionId, const QString &chip,
                                                   std::function<void(Async::Result<ExtensionRadioPage>)> done,
                                                   const QString &accountPin)
{
    Json params = {{"session_id", jsonqt::jstr(sessionId)}, {"chip", jsonqt::jstr(chip)}};
    const auto routing = serviceRouting();
    return d->requestTrackAction(id, QStringLiteral("radio.tune"), std::move(params), accountPin,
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

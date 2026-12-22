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
                          const QJsonObject &reply, ExtensionRadioPage &out)
{
    out.sessionId = reply.value(QStringLiteral("session_id")).toString();
    if (out.sessionId.isEmpty() || out.sessionId.toUtf8().size() > 512) {
        return false;
    }
    out.title = plainText(reply.value(QStringLiteral("title")).toString());
    out.nextCursor = reply.value(QStringLiteral("next_cursor")).isString()
        ? reply.value(QStringLiteral("next_cursor")).toString()
        : QString{};
    if (!validBoundedToken(out.nextCursor, 4096)) {
        return false;
    }
    if (!reply.value(QStringLiteral("tracks")).isArray()) {
        return false;
    }
    const auto tracksArr = reply.value(QStringLiteral("tracks")).toArray();
    if (tracksArr.size() > 500) {
        return false;
    }
    const auto binding = ExtensionConnectionRef::read(reply);
    out.accountPin = binding ? binding->id : QString{};
    out.tracks.reserve(tracksArr.size());
    for (const auto &value : tracksArr) {
        const auto obj = value.toObject();
        Track track;
        if (!parseExtensionTrackObject(extensionId, obj, track)) {
            return false;
        }
        const QString item = obj.value(QStringLiteral("item")).toString();
        const QString scope = obj.value(QStringLiteral("scope")).toString().trimmed();
        const QString service = obj.value(QStringLiteral("service")).toString().trimmed();
        const QString listing = obj.value(QStringLiteral("listing")).toString().trimmed();
        if (!validListingField(listing)) {
            return false;
        }
        if (!listing.isEmpty()) track.extensionListingId = listing;
        applyEffectiveActionItemScope(track, routing, extensionId, out.accountPin, scope, service, item, listing);
        out.tracks.append(std::move(track));
    }
    if (reply.contains(QStringLiteral("chips"))) {
        if (!reply.value(QStringLiteral("chips")).isArray()) {
            return false;
        }
        const auto chipsArr = reply.value(QStringLiteral("chips")).toArray();
        if (chipsArr.size() > 32) {
            return false;
        }
        for (const auto &value : chipsArr) {
            const auto obj = value.toObject();
            const QString chipId = obj.value(QStringLiteral("id")).toString();
            const QString label = plainText(obj.value(QStringLiteral("label")).toString());
            if (chipId.isEmpty() || chipId.toUtf8().size() > 512 || label.isEmpty() || label.size() > 80) {
                return false;
            }
            out.chips.append({chipId, label, obj.value(QStringLiteral("active")).toBool()});
        }
    }
    return true;
}

static bool validPlaylistCursor(const QJsonValue &cursor)
{
    return cursor.isNull() || cursor.isUndefined()
        || (cursor.isString() && !cursor.toString().isEmpty() && validBoundedToken(cursor.toString(), 4096));
}
} // namespace
using namespace Qt::StringLiterals;

namespace muzaiten::extension_host_detail {

bool parseExtensionTrackObject(const QString &extensionId, const QJsonObject &object, Track &out)
{
    const QString item = object.value(QStringLiteral("item")).toString();
    out.title = plainText(object.value(QStringLiteral("title")).toString());
    if (item.isEmpty() || item.toUtf8().size() > 512 || item.contains(QChar::Null) || out.title.isEmpty()) {
        return false;
    }
    out.path = MediaRef{extensionId, item}.toUri();
    out.artistName = plainText(object.value(QStringLiteral("artist")).toString());
    out.albumArtistName = plainText(object.value(QStringLiteral("album_artist")).toString());
    out.albumTitle = plainText(object.value(QStringLiteral("album")).toString());
    out.date = plainText(object.value(QStringLiteral("date")).toString());
    out.codec = plainText(object.value(QStringLiteral("codec")).toString());
    out.durationMs = std::max<qint64>(0, object.value(QStringLiteral("duration_ms")).toInteger());
    out.trackNumber = std::max(0, object.value(QStringLiteral("track_number")).toInt());
    out.discNumber = std::max(0, object.value(QStringLiteral("disc_number")).toInt());
    out.sampleRateHz = std::max(0, object.value(QStringLiteral("sample_rate_hz")).toInt());
    out.bitDepth = std::max(0, object.value(QStringLiteral("bit_depth")).toInt());
    out.channels = std::max(0, object.value(QStringLiteral("channels")).toInt());
    if (const auto artVal = object.value(QStringLiteral("artwork")); !artVal.isUndefined() && !artVal.isNull()) {
        if (const auto parsed = ExtensionArtworkDescriptor::parse(artVal)) {
            out.extensionArtworkRef = parsed->ref;
            out.extensionArtworkSha256 = parsed->sha256Hex();
            out.extensionArtworkWidth = parsed->width.value_or(0);
            out.extensionArtworkHeight = parsed->height.value_or(0);
            out.extensionArtworkProvisional = parsed->provisional;
        }
    }
    const QString likeStatus = plainText(object.value(QStringLiteral("like_status")).toString()).toLower();
    if (likeStatus == QLatin1String("like") || likeStatus == QLatin1String("dislike")
        || likeStatus == QLatin1String("indifferent")) {
        out.extensionLikeStatus = likeStatus;
    }
    const QString albumKey = plainText(object.value(QStringLiteral("album_key")).toString());
    if (!albumKey.isEmpty() && albumKey.size() <= 512) out.extensionAlbumKey = albumKey;
    const QString artistKey = plainText(object.value(QStringLiteral("artist_key")).toString());
    if (!artistKey.isEmpty() && artistKey.size() <= 512) out.extensionArtistKey = artistKey;
    const QString isrc = plainText(object.value(QStringLiteral("isrc")).toString());
    if (!isrc.isEmpty() && isrc.size() <= 32 && !isrc.contains(QLatin1String("://")))
        out.isrc = isrc;
    return true;
}

} // namespace muzaiten::extension_host_detail

bool ExtensionHost::Impl::registerLease(const MediaLease &lease)
{
    if (shuttingDown || lease.extensionId.isEmpty() || lease.leaseId.isEmpty()) return false;
    auto *entry = find(lease.extensionId);
    if (!entry || !live(*entry, lease.processGeneration) || entry->removing || entry->opening) return false;
    if (entry->manifest.status.granted.contains(QStringLiteral("connections"))) {
        if (!entry->binding || entry->binding->id != lease.connectionId
            || entry->binding->generation != lease.connectionGeneration)
            return false;
    }
    const auto existing = entry->leases.constFind(lease.leaseId);
    if (existing != entry->leases.cend()) {
        if (existing->processGeneration == lease.processGeneration
            && (existing->occurrenceId != lease.occurrenceId
                || existing->connectionId != lease.connectionId
                || existing->connectionGeneration != lease.connectionGeneration))
            return false;
    } else if (lease.speculative
               && entry->leases.size() + std::ranges::count(entry->pendingLeaseResolves, lease.connectionId)
                   >= entry->manifest.status.streamingCapacity.peakLiveLeases) {
        return false;
    }
    entry->leases.insert(lease.leaseId, lease);
    entry->idleSince = now();
    syncMaintenanceTimer();
    return true;
}

std::optional<quint64> ExtensionHost::Impl::beginRead(const PlayableSource &source, bool speculative)
{
    auto *entry = find(source.extensionId);
    if (!entry || !live(*entry, source.processGeneration) || entry->removing) return std::nullopt;
    if (speculative) {
        const auto &cap = entry->manifest.status.streamingCapacity;
        if (entry->readCount(source.connectionId) >= cap.concurrentReads) return std::nullopt;
        if (source.lease.valid() && !entry->leases.contains(source.lease.leaseId)) return std::nullopt;
        if (entry->readCount(source.connectionId, true) >= cap.concurrentReads - 1)
            return std::nullopt;
    }
    const auto token = ++nextRequest;
    entry->readReservations.insert(token, {source.connectionId, source.queueOccurrenceId,
        source.lease.leaseId, source.processGeneration, speculative});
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
    QJsonObject params{
        {QStringLiteral("lease"), lease.leaseId},
        {QStringLiteral("occurrence"), lease.occurrenceId},
    };
    if (!lease.connectionId.isEmpty() && lease.connectionGeneration > 0) {
        params.insert(QStringLiteral("connection"), lease.connectionId);
        params.insert(QStringLiteral("generation"), lease.connectionGeneration);
    } else if (entry.binding) {
        const auto ctx = entry.binding->toJson();
        for (auto it = ctx.begin(); it != ctx.end(); ++it) params.insert(it.key(), it.value());
    }
    const auto reqId = ++nextRequest;
    entry.process->request(reqId, QStringLiteral("lease.release"), params, 2000, [](Async::Result<QJsonObject>) {}, 0, lease.speculative);
}

void ExtensionHost::Impl::releaseLease(const MediaLease &lease)
{
    if (lease.extensionId.isEmpty() || lease.leaseId.isEmpty()) return;
    auto *entry = find(lease.extensionId);
    if (!entry) return;
    const bool scopedConnections = entry->manifest.status.granted.contains(QStringLiteral("connections"));
    const auto it = entry->leases.find(lease.leaseId);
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
    const auto failCheck = [this, reqId, &done](QString code) {
        QTimer::singleShot(0, q, [reqId, code = std::move(code), cb = std::move(done)]() mutable {
            if (cb) cb({reqId, 0, Async::Status::Failed, {},
                        {std::move(code), QStringLiteral("Extension playback lease is unavailable")}});
        });
        return reqId;
    };
    auto *entry = find(lease.extensionId);
    if (shuttingDown || !entry || !live(*entry, lease.processGeneration) || entry->removing || entry->opening
        || !entry->manifest.status.granted.contains(QStringLiteral("lease"))) {
        return failCheck(QStringLiteral("lease_unavailable"));
    }
    const auto held = entry->leases.constFind(lease.leaseId);
    if (held == entry->leases.cend() || held->processGeneration != lease.processGeneration
        || held->occurrenceId != lease.occurrenceId) {
        return failCheck(QStringLiteral("lease_unavailable"));
    }
    if (entry->manifest.status.granted.contains(QStringLiteral("connections"))) {
        if (!entry->binding || entry->binding->id != lease.connectionId
            || entry->binding->generation != lease.connectionGeneration)
            return failCheck(QStringLiteral("stale_connection"));
    }
    QJsonObject params{
        {QStringLiteral("lease"), lease.leaseId},
        {QStringLiteral("occurrence"), lease.occurrenceId},
    };
    if (entry->binding) {
        const auto ctx = entry->binding->toJson();
        for (auto it = ctx.begin(); it != ctx.end(); ++it) params.insert(it.key(), it.value());
    }
    requests.insert(reqId, lease.extensionId);
    entry->idleSince = now();
    const QString extId = lease.extensionId;
    const QString leaseId = lease.leaseId;
    const quint64 generation = lease.processGeneration;
    entry->process->request(reqId, QStringLiteral("lease.check"), params, 4000,
        [this, reqId, extId, leaseId, generation, done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            requests.remove(reqId);
            auto *current = find(extId);
            if (!reply.ok()) {
                if (current && current->generation == generation) current->leases.remove(leaseId);
                if (done) done({reqId, 0, Async::Status::Failed, {},
                                {reply.error.code.isEmpty() ? QStringLiteral("lease_unavailable") : reply.error.code,
                                 QStringLiteral("Extension playback lease is unavailable")}});
                return;
            }
            qint64 expiresAtMs = 0;
            const bool validExpiry = extensionPositiveInteger(reply.value->value(QStringLiteral("expires_at_ms")), expiresAtMs)
                && expiresAtMs > now() + 30000;
            if (!current || !live(*current, generation) || !current->leases.contains(leaseId) || !validExpiry) {
                if (current && current->generation == generation) current->leases.remove(leaseId);
                if (done) done({reqId, 0, Async::Status::Failed, {},
                                {QStringLiteral("lease_unavailable"),
                                 QStringLiteral("Extension playback lease is unavailable")}});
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

bool ExtensionHost::Impl::libraryRequestBinding(const Entry &entry, quint64 generation, const QJsonObject &params,
                           const QString &capability, std::optional<ExtensionConnectionRef> &scopedOut,
                           QString &errorOut) const
{
    if (!entry.manifest.status.granted.contains(capability)) {
        errorOut = QStringLiteral("capability_denied");
        return false;
    }
    const auto approved = readApproval(settings.setting(approvalKey(entry.manifest.status.id)));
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
        QMutexLocker lock(&publicCache->mutex);
        for (auto it = entry.publicProvenance.cbegin(); it != entry.publicProvenance.cend(); ++it)
            publicCache->checkedByOwnerKey.remove(it.key().cacheKey());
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
        if (const auto ref = MediaRef::fromUri(track.path); ref && !ref->extensionId.isEmpty() && !ref->item.isEmpty()) {
            ownerKeys.append(ExtensionTrackOwnerKey{
                ref->toUri(), ExtensionCatalogue::ObservationScope::Public, ref->extensionId, {}}.cacheKey());
        }
        if (routing && track.extensionListing && !track.extensionListing->accountScoped
            && !track.extensionListing->service.isEmpty() && !track.extensionListing->key.isEmpty()) {
            for (const auto &prov : routing->eligibleProviders(track.extensionListing->service)) {
                const QString uri = MediaRef{prov.id, track.extensionListing->key}.toUri();
                const QString key = ExtensionTrackOwnerKey{
                    uri, ExtensionCatalogue::ObservationScope::Public, prov.id, {}}.cacheKey();
                if (!ownerKeys.contains(key)) ownerKeys.append(key);
            }
        }
        if (ownerKeys.isEmpty()) return std::nullopt;
        PublicExtensionMetadata out;
        QMutexLocker lock(&state->mutex);
        const auto merge = [&](const QHash<QString, PublicExtensionMetadata> &map) {
            for (const QString &key : ownerKeys) {
                if (const auto it = map.constFind(key); it != map.cend()) {
                    if (out.title.isEmpty() && !it->title.isEmpty()) out.title = it->title;
                    if (out.durationMs <= 0 && it->durationMs > 0) out.durationMs = it->durationMs;
                    out.found |= it->found;
                }
            }
        };
        merge(state->checkedByOwnerKey);
        if (out.title.isEmpty() || out.durationMs <= 0)
            merge(state->cachedByOwnerKey);
        if (!out.found && out.title.isEmpty() && out.durationMs <= 0)
            return std::nullopt;
        out.found = true;
        return out;
    };
}

void ExtensionHost::Impl::requestLibraryRead(Entry &entry, quint64 generation, const QJsonObject &params,
                        const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
                        ExtensionProcess::IncomingReply reply)
{
    std::optional<ExtensionConnectionRef> scoped;
    QString err;
    if (!libraryRequestBinding(entry, generation, params, QStringLiteral("library.read"), scoped, err)) {
        reply({}, err);
        return;
    }
    if (!catalogueOwner) {
        reply({}, QStringLiteral("storage_unavailable"));
        return;
    }
    const auto approved = readApproval(settings.setting(approvalKey(entry.manifest.status.id)));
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
    const QDeadlineTimer deadline(750, Qt::PreciseTimer);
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
    auto *watch = new QFutureWatcher<LibraryReadResult>(q);
    QObject::connect(watch, &QFutureWatcher<LibraryReadResult>::finished, q,
        [this, id, generation, scoped, connId, connGen, queryDigest = parsed->queryDigest,
         incoming, job, watch, reply = std::move(reply)]() mutable {
            watch->deleteLater();
            auto result = watch->future().takeResult();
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
            QJsonObject response = scoped ? scoped->toJson() : QJsonObject{};
            response.insert(QStringLiteral("revision"), static_cast<qint64>(result->revision));
            response.insert(QStringLiteral("items"), result->items);
            if (result->hasMore) {
                const QString cursor = QUuid::createUuid().toString(QUuid::WithoutBraces);
                while (current->libraryCursorOrder.size() >= ExtensionLibrary::maxCursorsPerExtension) {
                    const QString evicted = current->libraryCursorOrder.takeFirst();
                    current->libraryCursors.remove(evicted);
                }
                current->libraryCursors.insert(cursor, {generation, connId, connGen, queryDigest, result->next});
                current->libraryCursorOrder.append(cursor);
                response.insert(QStringLiteral("next"), cursor);
            } else {
                response.insert(QStringLiteral("next"), QJsonValue());
            }
            current->idleSince = now();
            reply(std::move(response), {});
        });
    watch->setFuture(job->start());
}

void ExtensionHost::Impl::requestLibraryCommand(Entry &entry, quint64 generation, const QJsonObject &params,
                           const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
                           ExtensionProcess::IncomingReply reply)
{
    std::optional<ExtensionConnectionRef> scoped;
    QString err;
    if (!libraryRequestBinding(entry, generation, params, QStringLiteral("library.command"), scoped, err)) {
        reply({}, err);
        return;
    }
    if (!catalogueOwner) {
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
    const auto submitted = catalogueOwner->submit(q, std::move(command),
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

Async::RequestId ExtensionHost::invokeAction(const QString &id, const QString &action, const QJsonObject &input,
                                            std::function<void(Async::Result<ActionResult>)> done)
{
    const auto *entry = d->find(id);
    const bool exists = entry && std::any_of(entry->manifest.status.actions.cbegin(), entry->manifest.status.actions.cend(),
                                           [&](const auto &a) { return a.id == action; });
    if (!exists || QJsonDocument(input).toJson(QJsonDocument::Compact).size() > 16384) {
        const auto request = ++d->nextRequest;
        QTimer::singleShot(0, this, [done = std::move(done), request]() mutable {
            done({request, 0, Async::Status::Failed, {}, {QStringLiteral("invalid_extension_action"), QStringLiteral("Invalid extension action or input")}});
        });
        return request;
    }
    const auto routing = serviceRouting();
    return d->request(id, QStringLiteral("actions.invoke"), {{QStringLiteral("action"), action}, {QStringLiteral("input"), input}},
        [id, routing, done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            Async::Result<ActionResult> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ActionResult actionResult;
                actionResult.kind = reply.value->value(QStringLiteral("kind")).toString();
                bool valid = true;
                if (actionResult.kind == QStringLiteral("message"))
                    actionResult.message = plainText(reply.value->value(QStringLiteral("text")).toString());
                else if (actionResult.kind == QStringLiteral("enqueue") || actionResult.kind == QStringLiteral("play-next") || actionResult.kind == QStringLiteral("play-now")) {
                    const auto items = reply.value->value(QStringLiteral("items")).toArray();
                    valid = reply.value->value(QStringLiteral("items")).isArray() && items.size() <= 5000;
                    const QString connId = reply.value->value(QStringLiteral("connection")).toString();
                    for (const auto &value : items) {
                        const auto object = value.toObject();
                        const QString item = object.value(QStringLiteral("item")).toString();
                        Track track;
                        track.title = plainText(object.value(QStringLiteral("title")).toString());
                        if (item.isEmpty() || item.toUtf8().size() > 512 || item.contains(QChar::Null) || track.title.isEmpty()) { valid = false; break; }
                        track.path = MediaRef{id, item}.toUri();
                        track.artistName = plainText(object.value(QStringLiteral("artist")).toString());
                        track.albumArtistName = plainText(object.value(QStringLiteral("album_artist")).toString());
                        track.albumTitle = plainText(object.value(QStringLiteral("album")).toString());
                        track.date = plainText(object.value(QStringLiteral("date")).toString());
                        track.codec = plainText(object.value(QStringLiteral("codec")).toString());
                        track.durationMs = std::max<qint64>(0, object.value(QStringLiteral("duration_ms")).toInteger());
                        track.trackNumber = std::max(0, object.value(QStringLiteral("track_number")).toInt());
                        track.discNumber = std::max(0, object.value(QStringLiteral("disc_number")).toInt());
                        track.sampleRateHz = std::max(0, object.value(QStringLiteral("sample_rate_hz")).toInt());
                        track.bitDepth = std::max(0, object.value(QStringLiteral("bit_depth")).toInt());
                        track.channels = std::max(0, object.value(QStringLiteral("channels")).toInt());
                        const QString scope = object.value(QStringLiteral("scope")).toString().trimmed();
                        const QString service = object.value(QStringLiteral("service")).toString().trimmed();
                        const QString listing = object.value(QStringLiteral("listing")).toString().trimmed();
                        if (!validListingField(listing)) { valid = false; break; }
                        if (!listing.isEmpty()) track.extensionListingId = listing;
                        applyEffectiveActionItemScope(track, routing.get(), id, connId, scope, service, item, listing);
                        const QString likeStatus = plainText(object.value(QStringLiteral("like_status")).toString()).toLower();
                        if (likeStatus == QLatin1String("like") || likeStatus == QLatin1String("dislike")
                            || likeStatus == QLatin1String("indifferent")) {
                            track.extensionLikeStatus = likeStatus;
                        }
                        const QString albumKey = plainText(object.value(QStringLiteral("album_key")).toString());
                        if (!albumKey.isEmpty() && albumKey.size() <= 512) track.extensionAlbumKey = albumKey;
                        const QString artistKey = plainText(object.value(QStringLiteral("artist_key")).toString());
                        if (!artistKey.isEmpty() && artistKey.size() <= 512) track.extensionArtistKey = artistKey;
                        const QString isrc = plainText(object.value(QStringLiteral("isrc")).toString());
                        if (!isrc.isEmpty() && isrc.size() <= 32 && !isrc.contains(QLatin1String("://")))
                            track.isrc = isrc;
                        if (const auto artVal = object.value(QStringLiteral("artwork"));
                            !artVal.isUndefined() && !artVal.isNull()) {
                            if (const auto parsed = ExtensionArtworkDescriptor::parse(artVal)) {
                                track.extensionArtworkRef = parsed->ref;
                                track.extensionArtworkSha256 = parsed->sha256Hex();
                                track.extensionArtworkWidth = parsed->width.value_or(0);
                                track.extensionArtworkHeight = parsed->height.value_or(0);
                                track.extensionArtworkProvisional = parsed->provisional;
                            }
                        }
                        actionResult.tracks.append(std::move(track));
                    }
                } else valid = false;
                if (valid) result.value = std::move(actionResult);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {QStringLiteral("invalid_action_result"), QStringLiteral("Extension returned an invalid action result")};
                }
            }
            done(std::move(result));
        });
}


Async::RequestId ExtensionHost::listExtensionPlaylists(const QString &id, const QString &cursor,
                                                       std::function<void(Async::Result<ExtensionPlaylistList>)> done,
                                                      const QString &accountPin)
{
    QJsonObject params;
    if (!cursor.isEmpty()) params.insert(QStringLiteral("cursor"), cursor);
    return d->requestTrackAction(id, QStringLiteral("playlists.list"), std::move(params), accountPin,
        [done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            Async::Result<ExtensionPlaylistList> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                const auto arr = reply.value->value(QStringLiteral("playlists")).toArray();
                bool valid = reply.value->value(QStringLiteral("playlists")).isArray() && arr.size() <= 500
                    && validPlaylistCursor(reply.value->value(u"next"_s));
                QSet<QString> ids;
                ExtensionPlaylistList list;
                list.nextCursor = reply.value->value(QStringLiteral("next")).isString()
                    ? reply.value->value(QStringLiteral("next")).toString() : QString{};
                for (const auto &val : arr) {
                    const auto obj = val.toObject();
                    ExtensionPlaylistSummary summary;
                    summary.id = obj.value(QStringLiteral("id")).toString();
                    summary.title = plainText(obj.value(QStringLiteral("title")).toString());
                    summary.revision = obj.value(QStringLiteral("revision")).toString();
                    summary.itemCount = obj.value(QStringLiteral("item_count")).toInt(-1);
                    summary.editable = obj.value(QStringLiteral("editable")).toBool(false);
                    if (summary.id.trimmed().isEmpty() || summary.id.toUtf8().size() > 512 || summary.title.isEmpty()
                        || summary.id.contains(QChar::Null) || ids.contains(summary.id)) {
                        valid = false;
                        break;
                    }
                    ids.insert(summary.id);
                    list.playlists.append(std::move(summary));
                }
                if (valid) result.value = std::move(list);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {QStringLiteral("invalid_playlist_list"), QStringLiteral("Extension returned an invalid playlist list")};
                }
            }
            done(std::move(result));
        });
}

Async::RequestId ExtensionHost::readExtensionPlaylist(const QString &id, const QString &playlistId, const QString &cursor,
                                                      std::function<void(Async::Result<ExtensionPlaylistDetail>)> done,
                                                      const QString &accountPin)
{
    QJsonObject params{{QStringLiteral("playlist_id"), playlistId}};
    if (!cursor.isEmpty()) params.insert(QStringLiteral("cursor"), cursor);
    const auto routing = serviceRouting();
    return d->requestTrackAction(id, QStringLiteral("playlists.read"), std::move(params), accountPin,
        [id, playlistId, routing, done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            Async::Result<ExtensionPlaylistDetail> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionPlaylistDetail detail;
                detail.playlistId = reply.value->value(QStringLiteral("playlist_id")).toString();
                detail.title = plainText(reply.value->value(QStringLiteral("title")).toString());
                detail.revision = reply.value->value(QStringLiteral("revision")).toString();
                detail.editable = reply.value->value(QStringLiteral("editable")).toBool(false);
                detail.complete = reply.value->value(u"complete"_s).toBool();
                detail.collectionKind = reply.value->value(u"collection_kind"_s).toString();
                detail.ordering = reply.value->value(u"ordering"_s).toString();
                const auto total = reply.value->value(u"total_count"_s);
                detail.totalCount = total.toInt(-1);
                const auto orderingsVal = reply.value->value(u"available_orderings"_s);
                const auto orderingsArr = orderingsVal.toArray();
                bool orderingsValid = orderingsVal.isUndefined() || orderingsVal.isNull()
                    || (orderingsVal.isArray() && orderingsArr.size() <= 32);
                if (orderingsValid && orderingsVal.isArray()) {
                    for (const auto &value : orderingsArr) {
                        if (!value.isString() || value.toString().isEmpty()
                            || !validBoundedToken(value.toString(), 64)) {
                            orderingsValid = false;
                            break;
                        }
                        detail.availableOrderings.append(value.toString());
                    }
                }
                detail.nextCursor = reply.value->value(QStringLiteral("next")).isString()
                    ? reply.value->value(QStringLiteral("next")).toString() : QString{};
                const auto itemsVal = reply.value->value(QStringLiteral("items"));
                const auto itemsArr = itemsVal.toArray();
                bool valid = !playlistId.isEmpty() && detail.playlistId == playlistId
                    && !detail.revision.trimmed().isEmpty() && validBoundedToken(detail.revision, 512)
                    && validBoundedToken(detail.collectionKind, 64)
                    && validBoundedToken(detail.ordering, 64)
                    && orderingsValid
                    && validPlaylistCursor(reply.value->value(u"next"_s))
                    && (total.isUndefined() || total.isNull() || detail.totalCount >= 0)
                    && itemsVal.isArray() && itemsArr.size() <= 5000;
                QSet<QString> keys;
                const QString connId = reply.value->value(QStringLiteral("connection")).toString();
                for (const auto &val : itemsArr) {
                    const auto obj = val.toObject();
                    ExtensionPlaylistItem entry;
                    entry.item = obj.value(QStringLiteral("item")).toString();
                    entry.occurrenceKey = obj.value(QStringLiteral("occurrence_key")).toString();
                    qint64 added = 0;
                    if (extensionPositiveInteger(obj.value(u"added_at_ms"_s), added)) entry.addedAtMs = added;
                    auto display = obj;
                    if (display.value(u"title"_s).toString().isEmpty()) display.insert(u"title"_s, entry.item);
                    if (entry.occurrenceKey.trimmed().isEmpty() || entry.occurrenceKey.contains(QChar::Null)
                        || keys.contains(entry.occurrenceKey) || !parseExtensionTrackObject(id, display, entry.track)) {
                        valid = false;
                        break;
                    }
                    const QString scope = obj.value(QStringLiteral("scope")).toString().trimmed();
                    const QString service = obj.value(QStringLiteral("service")).toString().trimmed();
                    const QString listing = obj.value(QStringLiteral("listing")).toString().trimmed();
                    if (!validListingField(listing)) {
                        valid = false;
                        break;
                    }
                    if (!listing.isEmpty()) entry.track.extensionListingId = listing;
                    applyEffectiveActionItemScope(entry.track, routing.get(), id, connId, scope, service, entry.item, listing);
                    entry.track.queueOccurrenceId = entry.occurrenceKey;
                    keys.insert(entry.occurrenceKey);
                    detail.items.append(std::move(entry));
                }
                if (valid) result.value = std::move(detail);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {QStringLiteral("invalid_playlist_detail"), QStringLiteral("Extension returned an invalid playlist detail")};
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
    QJsonObject params;
    if (confirmedReadd) params.insert(QStringLiteral("confirm_readd"), true);
    if (!playlistId.isEmpty()) params.insert(QStringLiteral("playlist_id"), playlistId);
    if (!expectedRevision.isEmpty()) params.insert(QStringLiteral("expected_revision"), expectedRevision);
    QJsonArray opsArr;
    for (const auto &op : ops) opsArr.append(op.toJson());
    params.insert(QStringLiteral("ops"), opsArr);
    return d->requestTrackAction(id, QStringLiteral("playlists.apply_diff"), std::move(params), accountPin,
        [playlistId, done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            Async::Result<ExtensionPlaylistApplyResult> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionPlaylistApplyResult applied;
                applied.playlistId = reply.value->value(QStringLiteral("playlist_id")).toString();
                applied.revision = reply.value->value(QStringLiteral("revision")).toString();
                bool valid = !applied.playlistId.isEmpty() && !applied.revision.trimmed().isEmpty()
                    && (playlistId.isEmpty() || playlistId == applied.playlistId);
                QSet<QString> seenKeys;
                if (reply.value->contains(QStringLiteral("occurrence_keys"))) {
                    const auto keysVal = reply.value->value(QStringLiteral("occurrence_keys"));
                    if (!keysVal.isArray()) {
                        valid = false;
                    } else {
                        for (const auto &val : keysVal.toArray()) {
                            const auto obj = val.toObject();
                            const QString item = obj.value(QStringLiteral("item")).toString();
                            const QString occ = obj.value(QStringLiteral("occurrence_key")).toString();
                            if (item.isEmpty() || occ.isEmpty() || seenKeys.contains(occ)) { valid = false; break; }
                            seenKeys.insert(occ);
                            applied.occurrenceKeys.append({item, occ});
                        }
                    }
                }
                if (valid) result.value = std::move(applied);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {QStringLiteral("invalid_playlist_apply"), QStringLiteral("Extension returned an invalid playlist diff reply")};
                }
            }
            done(std::move(result));
        });
}

Async::RequestId ExtensionHost::sendTrackFeedback(const QString &id, const QString &item, const QString &feedback,
                                                  std::function<void(Async::Result<ExtensionTrackFeedbackResult>)> done,
                                                  const QString &connectionId)
{
    QJsonObject params{{QStringLiteral("item"), item}, {QStringLiteral("feedback"), feedback}};
    if (!connectionId.isEmpty()) params.insert(QStringLiteral("connection"), connectionId);
    return d->request(id, QStringLiteral("track.feedback"), params,
        [done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            Async::Result<ExtensionTrackFeedbackResult> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionTrackFeedbackResult fb{
                    reply.value->value(QStringLiteral("item")).toString(),
                    reply.value->value(QStringLiteral("feedback")).toString()
                };
                if (!fb.item.isEmpty() && (fb.feedback == QStringLiteral("like")
                    || fb.feedback == QStringLiteral("dislike") || fb.feedback == QStringLiteral("clear"))) {
                    result.value = std::move(fb);
                } else {
                    result.status = Async::Status::Failed;
                    result.error = {QStringLiteral("invalid_feedback_reply"), QStringLiteral("Extension returned an invalid feedback reply")};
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
    const auto entry = routing->extension(extensionId);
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
    if (d->catalogueOwner) {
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
    QMutexLocker lock(&d->publicCache->mutex);
    if (!d->publicCache->cachedByOwnerKey.contains(ownerCacheKey)) {
        while (d->publicCache->cachedOrder.size() >= kMaxCachedPublicMetadata) {
            d->publicCache->cachedByOwnerKey.remove(d->publicCache->cachedOrder.takeFirst());
        }
        d->publicCache->cachedOrder.append(ownerCacheKey);
    }
    auto &entry = d->publicCache->cachedByOwnerKey[ownerCacheKey];
    if (entry.title.isEmpty() && !title.isEmpty()) entry.title = title;
    if (entry.durationMs <= 0 && durationMs > 0) entry.durationMs = durationMs;
    entry.found = true;
}

ExtensionRadioSeed ExtensionHost::radioSeedFromTrack(const QString &extensionId, const Track &seedTrack,
                                                     const QString &accountPin) const
{
    const auto routing = serviceRouting();
    const auto extEntry = routing ? routing->extension(extensionId) : std::nullopt;
    const QString targetConn = accountPin.isEmpty() && extEntry ? extEntry->activeConnectionId : accountPin;
    QSet<QString> allowedConnections;
    if (!targetConn.isEmpty()) allowedConnections.insert(targetConn);
    if (extEntry && extEntry->activeConnectionId == targetConn) {
        if (!extEntry->activeAccountId.isEmpty()) allowedConnections.insert(extEntry->activeAccountId);
        for (const QString &cid : extEntry->activeAccountConnectionIds) {
            if (!cid.isEmpty()) allowedConnections.insert(cid);
        }
    }
    std::optional<muzaiten::domain::CoreStore> core;
    if (d->catalogueOwner) {
        if (auto opened = muzaiten::domain::CoreStore::open(d->catalogueOwner->ratingCorePath()))
            core.emplace(std::move(*opened));
    }
    const auto display = extensionFacingDisplayFields(
        seedTrack, extensionId, targetConn, allowedConnections,
        core ? &*core : nullptr, routing.get(), d->makePublicCacheLookup(routing));
    const bool isExtensionRow = seedTrack.hasServiceSource() || !seedTrack.extensionListingId.isEmpty();
    ExtensionRadioSeed seed;
    seed.kind = QStringLiteral("track");
    seed.title = (!isExtensionRow && display.title.isEmpty()) ? seedTrack.filename : display.title;
    seed.artist = display.artistName.isEmpty() ? display.albumArtistName : display.artistName;
    seed.album = display.albumTitle;
    seed.durationMs = display.durationMs;
    return seed;
}

Async::RequestId ExtensionHost::startExtensionRadio(const QString &id, const ExtensionRadioSeed &seed, const QString &chip,
                                                    std::function<void(Async::Result<ExtensionRadioPage>)> done,
                                                      const QString &accountPin)
{
    QJsonObject params{{QStringLiteral("seed"), seed.toJson()}};
    if (!chip.isEmpty()) params.insert(QStringLiteral("chip"), chip);
    const auto routing = serviceRouting();
    const auto route = routing->extension(id);
    const auto pin = accountPin.isEmpty() && route ? route->activeConnectionId : accountPin;
    return d->requestTrackAction(id, QStringLiteral("radio.start"), std::move(params), pin,
        [id, routing, done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            Async::Result<ExtensionRadioPage> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionRadioPage page;
                if (parseRadioPageObject(id, routing.get(), *reply.value, page)) result.value = std::move(page);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {QStringLiteral("invalid_radio_reply"), QStringLiteral("Extension returned an invalid radio page")};
                }
            }
            done(std::move(result));
        }, extensionUsesConnections(id));
}

Async::RequestId ExtensionHost::nextExtensionRadio(const QString &id, const QString &sessionId, const QString &cursor,
                                                   std::function<void(Async::Result<ExtensionRadioPage>)> done,
                                                   const QString &accountPin)
{
    QJsonObject params{{QStringLiteral("session_id"), sessionId}, {QStringLiteral("cursor"), cursor}};
    const auto routing = serviceRouting();
    return d->requestTrackAction(id, QStringLiteral("radio.next"), std::move(params), accountPin,
        [id, routing, done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            Async::Result<ExtensionRadioPage> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionRadioPage page;
                if (parseRadioPageObject(id, routing.get(), *reply.value, page)) result.value = std::move(page);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {QStringLiteral("invalid_radio_reply"), QStringLiteral("Extension returned an invalid radio continuation")};
                }
            }
            done(std::move(result));
        }, extensionUsesConnections(id));
}

Async::RequestId ExtensionHost::tuneExtensionRadio(const QString &id, const QString &sessionId, const QString &chip,
                                                   std::function<void(Async::Result<ExtensionRadioPage>)> done,
                                                   const QString &accountPin)
{
    QJsonObject params{{QStringLiteral("session_id"), sessionId}, {QStringLiteral("chip"), chip}};
    const auto routing = serviceRouting();
    return d->requestTrackAction(id, QStringLiteral("radio.tune"), std::move(params), accountPin,
        [id, routing, done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            Async::Result<ExtensionRadioPage> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionRadioPage page;
                if (parseRadioPageObject(id, routing.get(), *reply.value, page)) result.value = std::move(page);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {QStringLiteral("invalid_radio_reply"), QStringLiteral("Extension returned an invalid radio tune reply")};
                }
            }
            done(std::move(result));
        }, extensionUsesConnections(id));
}

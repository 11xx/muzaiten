#include "app/AppCoreInternal.h"

namespace muzaiten::app_core_detail {

void assignExtensionIdentity(Track &track, const muzaiten::domain::CoreStore *core,
                             const std::string &recording, const std::string &listing)
{
    using muzaiten::domain::AliasRelation;
    LocalCatalogueIdentity identity;
    identity.recording = QString::fromStdString(recording);
    identity.observedRecording = identity.recording;
    identity.canonicalRecording = identity.recording;
    if (core) {
        const auto canonical = core->canonical(AliasRelation::SameAs, recording);
        if (canonical && !canonical->canonical.empty())
            identity.canonicalRecording = QString::fromStdString(canonical->canonical);
    }
    track.localCatalogue = std::move(identity);
    if (!listing.empty()) track.extensionListingId = QString::fromStdString(listing);
}

} // namespace muzaiten::app_core_detail

namespace {

using muzaiten::app_core_detail::assignExtensionIdentity;

void applyReleaseArtwork(Track &track, const QString &albumKey, bool isPublic,
                         const ExtensionCatalogue::Artwork &art)
{
    if (albumKey.isEmpty() || (!track.extensionAlbumKey.isEmpty() && track.extensionAlbumKey != albumKey)
        || (!isPublic && (track.isPublicExtensionListing() || track.extensionConnectionId.isEmpty()))) return;
    if (mergeExtensionArtwork(track, art.ref, art.sha256 ? QString::fromLatin1(art.sha256->toHex()) : QString{},
            art.width.value_or(0), art.height.value_or(0), art.provisional, false,
            isPublic && !track.isPublicExtensionListing(), false)) {
        track.extensionAlbumKey = albumKey;
    }
}

AppCore::PlayItemClass classifyCataloguePlayItemClass(ExtensionCatalogue::SubjectKind kind,
                                                      const QString &collectionKind,
                                                      bool isDynamic)
{
    if (isDynamic || collectionKind == QLatin1String("generated")
        || kind == ExtensionCatalogue::SubjectKind::Playlist) {
        return AppCore::PlayItemClass::Collection;
    }
    return AppCore::PlayItemClass::Item;
}

using ExtensionCatalogue::ObservationScope;

// The first key is the current route. Retired pins are eligible only with
// routing proof that they belong to that same account.
QVector<ExtensionTrackOwnerKey> artworkOwners(const QString &uri, const QString &extensionId,
                                             const QString &connectionId, const ServiceRoutingTable *routing)
{
    const auto parsed = MediaRef::fromUri(uri);
    if (!parsed || parsed->extensionId != extensionId || connectionId != connectionId.trimmed()) return {};
    if (connectionId.isEmpty()) return {{uri, ObservationScope::Public, extensionId, {}}};
    const auto active = routing ? routing->connectionForAccountPin(extensionId, connectionId) : std::nullopt;
    QVector<ExtensionTrackOwnerKey> keys;
    const auto add = [&](const QString &pin) {
        const ExtensionTrackOwnerKey key{uri, ObservationScope::Account, extensionId, pin};
        if (key.valid() && !keys.contains(key)) keys.append(key);
    };
    if (active && !active->isEmpty()) {
        add(*active);
        if (const auto ext = routing->extension(extensionId)) {
            add(ext->activeAccountId);
            for (const auto &pin : ext->activeAccountConnectionIds) add(pin);
        }
    }
    add(connectionId);
    return keys;
}

} // namespace

std::optional<AppCore::PlayIntent> AppCore::parsePlayIntent(const QString &value)
{
    const QString norm = value.trimmed().toLower();
    if (norm.isEmpty() || norm == QLatin1String("default")) return PlayIntent::Default;
    if (norm == QLatin1String("append")) return PlayIntent::Append;
    if (norm == QLatin1String("replace")) return PlayIntent::Replace;
    return std::nullopt;
}

QString AppCore::queuePlayItemsMode() const
{
    if (!m_state) return QStringLiteral("append");
    const QString mode = m_state->setting(QStringLiteral("queue.play.items"), QStringLiteral("append"))
                             .trimmed().toLower();
    return mode == QLatin1String("replace") ? QStringLiteral("replace") : QStringLiteral("append");
}

QString AppCore::queuePlayCollectionsMode() const
{
    if (!m_state) return QStringLiteral("replace");
    const QString mode = m_state->setting(QStringLiteral("queue.play.collections"), QStringLiteral("replace"))
                             .trimmed().toLower();
    return mode == QLatin1String("append") ? QStringLiteral("append") : QStringLiteral("replace");
}

QJsonObject AppCore::queuePlayConfigJson() const
{
    return {
        {QStringLiteral("items"), queuePlayItemsMode()},
        {QStringLiteral("collections"), queuePlayCollectionsMode()},
    };
}

AppCore::QueuePlacement AppCore::resolvePlayPlacement(PlayItemClass itemClass, PlayIntent intent,
                                                      bool singleTrack) const
{
    QString mode;
    switch (intent) {
    case PlayIntent::Append:
        mode = QStringLiteral("append");
        break;
    case PlayIntent::Replace:
        mode = QStringLiteral("replace");
        break;
    case PlayIntent::Default:
        mode = itemClass == PlayItemClass::Item ? queuePlayItemsMode() : queuePlayCollectionsMode();
        break;
    }
    if (mode == QLatin1String("replace")) {
        return QueuePlacement::Replace;
    }
    return singleTrack ? QueuePlacement::Play : QueuePlacement::Append;
}

void AppCore::submitCatalogueAction(ExtensionCatalogue::ActionSelection selection, QJsonObject input,
    std::function<void(QJsonObject)> reply, PlayIntent intent)
{
    using namespace ExtensionCatalogue;
    using enum Component::Action;
    const auto reject = [reply](const QString &message) { reply({{QStringLiteral("error"), message}}); };
    const auto checked = m_extensions->checkedCatalogueAction(selection);
    if (m_shutdownStarted || !checked) return reject(QStringLiteral("Catalogue action is stale or unavailable."));
    if (const auto error = queuePrecondition({{QStringLiteral("revision"), static_cast<qint64>(selection.revision)}});
        !error.isEmpty()) return reject(error);
    if (checked->component.action != Invoke && !input.isEmpty())
        return reject(QStringLiteral("Unexpected catalogue action input."));
    if (checked->component.action == Rate || checked->component.action == Prefer) {
        if (!m_selectedHistory || !checked->item.isTrackLike() || checked->item.isBatchWrapper())
            return reject(QStringLiteral("Catalogue annotations need an accepted Core recording."));
        const auto core = muzaiten::domain::CoreStore::open(m_selectedHistory->corePath());
        if (!core) return reject(QStringLiteral("Core recordings are unavailable."));
        const auto routing = serviceRouting();
        const auto recording = resolveCatalogueItemObservation(
            *core, *routing, selection.session, checked->item,
            muzaiten::musicdata::RecordKind::Recording);
        if (!recording || recording->empty()) return reject(QStringLiteral("Unknown Core recording."));
        Track target;
        if (auto projected = projectTrackFromItem(selection.session.extension, selection.session.connection.id,
                                                  routing.get(), checked->item, false)) {
            target = std::move(*projected);
        } else {
            target.path = MediaRef{selection.session.extension, checked->item.source.ref.key}.toUri();
            applyEffectiveCatalogueScope(target, routing.get(), selection.session.extension,
                                         selection.session.connection.id, checked->item.source, /*playable=*/true);
        }
        return editPortableAnnotation(target, QString::fromStdString(*recording), checked->component.preference,
                                      checked->component.rating, reply);
    }

    const auto submitTracks = [this, selection, reply, reject](QVector<Track> tracks, QueuePlacement placement,
                                                               bool play = false,
                                                               std::optional<DynamicQueueContinuation> continuation = {}) {
        if (m_shutdownStarted || (placement != QueuePlacement::Replace && selection.revision != m_player->queueRevision()))
            return reject(QStringLiteral("Queue changed before the catalogue action completed."));
        if (tracks.isEmpty()) return reject(QStringLiteral("Catalogue item has no playable source."));
        if (placement != QueuePlacement::Replace) {
            if (!m_queueSession->hasObservedLink()) m_queueSession->markQueueAsSpontaneous();
            m_queueSession->setPlaylistMirrorSuppressed(true);
        }
        QScopedValueRollback setting(m_settingDynamicQueue, placement == QueuePlacement::Replace && continuation.has_value());
        auto receipt = submitQueueTracks(tracks, placement, play);
        m_queueSession->setPlaylistMirrorSuppressed(false);
        if (placement == QueuePlacement::Replace) {
            if (continuation && !m_player->queue().isEmpty()) {
                installDynamicQueueContinuation(std::move(*continuation));
            } else {
                clearDynamicQueueContinuation();
            }
        }
        receipt.insert(QStringLiteral("status"), ipcStatus());
        reply(receipt);
    };

    const auto enqueue = [submitTracks, selection, reject, item = checked->item,
                          routing = serviceRouting()](QueuePlacement placement, bool play = false) {
        auto track = projectTrackFromItem(selection.session.extension, selection.session.connection.id,
                                          routing.get(), item, true);
        if (!track) return reject(QStringLiteral("Catalogue item has no playable source."));
        submitTracks({std::move(*track)}, placement, play);
    };

    if (checked->component.action == Invoke) {
        const bool isStartRadio = checked->component.target == QLatin1String("start-radio");
        const bool isPlayCollection = checked->component.target == QLatin1String("play-collection");
        const auto actionSession = selection.session;
        const auto subjectRef = checked->item.source.ref;
        const auto subjectKind = checked->item.kind;
        const auto subjectArtwork = checked->item.artwork;
        const auto routing = serviceRouting();
        const bool publicArt = isEffectivePublicCatalogueSource(*routing, actionSession.extension, checked->item.source)
            && isPublicCatalogueSubject(routing->declaredServices(actionSession.extension), checked->item);
        m_extensions->invokeCatalogueAction(std::move(selection), std::move(input),
            [this, submitTracks, enqueue, reply, isStartRadio, isPlayCollection, actionSession, subjectRef, subjectKind,
             subjectArtwork, publicArt, intent,
             revision = m_player->queueRevision(), playing = m_player->currentOccurrenceId(),
             extId = actionSession.extension, connId = actionSession.connection.id](QJsonObject result) {
                if (isStartRadio && (m_shutdownStarted || revision != m_player->queueRevision()
                    || playing != m_player->currentOccurrenceId()))
                    return reply({{QStringLiteral("error"), QStringLiteral("Queue changed before radio started.")}});
                const auto queue = result.value(QStringLiteral("queue"));
                const bool isEnqueue = queue == QLatin1String("enqueue");
                const bool isPlayNext = queue == QLatin1String("play-next");
                const bool isPlayNow = queue == QLatin1String("play-now");
                if (!isEnqueue && !isPlayNext && !isPlayNow) return reply(std::move(result));
                const auto rawItems = result.value(QStringLiteral("items")).toArray();
                if (rawItems.isEmpty()) {
                    if (isEnqueue) return enqueue(QueuePlacement::Append, false);
                    if (isPlayNext) return enqueue(QueuePlacement::Next, false);
                    const auto itemClass = classifyCataloguePlayItemClass(
                        subjectKind,
                        result.value(QStringLiteral("collection_kind")).toString(),
                        result.value(QStringLiteral("is_dynamic")).toBool());
                    const auto placement = isStartRadio
                        ? QueuePlacement::Replace
                        : resolvePlayPlacement(itemClass, intent, itemClass == PlayItemClass::Item);
                    return enqueue(placement, true);
                }
                QVector<Track> tracks;
                tracks.reserve(rawItems.size());
                const auto actionRouting = serviceRouting();
                for (const auto &entry : rawItems) {
                    const auto obj = entry.toObject();
                    const QString itemKey = obj.value(QStringLiteral("item")).toString();
                    Track track;
                    track.title = obj.value(QStringLiteral("title")).toString().trimmed();
                    if (itemKey.isEmpty() || track.title.isEmpty()) continue;
                    track.path = MediaRef{extId, itemKey}.toUri();
                    const QString itemScope = obj.value(QStringLiteral("scope")).toString().trimmed();
                    const QString itemService = obj.value(QStringLiteral("service")).toString().trimmed();
                    const QString itemListing = obj.value(QStringLiteral("listing")).toString().trimmed();
                    if (!itemListing.isEmpty()) track.extensionListingId = itemListing;
                    applyEffectiveActionItemScope(track, actionRouting.get(), extId, connId,
                                                  itemScope, itemService, itemKey, itemListing);
                    track.artistName = obj.value(QStringLiteral("artist")).toString().trimmed();
                    track.albumArtistName = obj.value(QStringLiteral("album_artist")).toString().trimmed();
                    track.albumTitle = obj.value(QStringLiteral("album")).toString().trimmed();
                    track.date = obj.value(QStringLiteral("date")).toString().trimmed();
                    track.codec = obj.value(QStringLiteral("codec")).toString().trimmed();
                    track.durationMs = std::max<qint64>(0, obj.value(QStringLiteral("duration_ms")).toInteger());
                    track.trackNumber = std::max(0, obj.value(QStringLiteral("track_number")).toInt());
                    track.discNumber = std::max(0, obj.value(QStringLiteral("disc_number")).toInt());
                    track.sampleRateHz = std::max(0, obj.value(QStringLiteral("sample_rate_hz")).toInt());
                    track.bitDepth = std::max(0, obj.value(QStringLiteral("bit_depth")).toInt());
                    track.channels = std::max(0, obj.value(QStringLiteral("channels")).toInt());
                    const QString likeStatus = obj.value(QStringLiteral("like_status")).toString().trimmed().toLower();
                    if (likeStatus == QLatin1String("like") || likeStatus == QLatin1String("dislike")
                        || likeStatus == QLatin1String("indifferent")) {
                        track.extensionLikeStatus = likeStatus;
                    }
                    track.extensionAlbumKey = obj.value(QStringLiteral("album_key")).toString().trimmed();
                    track.extensionArtistKey = obj.value(QStringLiteral("artist_key")).toString().trimmed();
                    const QString isrc = obj.value(QStringLiteral("isrc")).toString().trimmed();
                    if (!isrc.isEmpty() && isrc.size() <= 32 && !isrc.contains(QLatin1String("://")))
                        track.isrc = isrc;
                    if (const auto art = obj.value(QStringLiteral("artwork")).toObject(); !art.isEmpty()) {
                        track.extensionArtworkRef = art.value(QStringLiteral("ref")).toString();
                        track.extensionArtworkSha256 = art.value(QStringLiteral("sha256")).toString();
                        track.extensionArtworkWidth = std::max(0, art.value(QStringLiteral("w")).toInt());
                        track.extensionArtworkHeight = std::max(0, art.value(QStringLiteral("h")).toInt());
                        track.extensionArtworkProvisional = art.value(QStringLiteral("provisional")).isBool()
                            && art.value(QStringLiteral("provisional")).toBool();
                    }
                    if (isPlayCollection && subjectKind == SubjectKind::Release && subjectArtwork) {
                        applyReleaseArtwork(track, subjectRef.key, publicArt, *subjectArtwork);
                    }
                    tracks.append(std::move(track));
                }
                QueuePlacement placement = QueuePlacement::Append;
                if (isPlayNext) {
                    placement = QueuePlacement::Next;
                } else if (isPlayNow) {
                    if (isStartRadio) {
                        placement = QueuePlacement::Replace;
                    } else {
                        const auto itemClass = classifyCataloguePlayItemClass(
                            subjectKind,
                            result.value(QStringLiteral("collection_kind")).toString(),
                            result.value(QStringLiteral("is_dynamic")).toBool());
                        placement = resolvePlayPlacement(itemClass, intent,
                                                         tracks.size() == 1 && itemClass == PlayItemClass::Item);
                    }
                }
                std::optional<DynamicQueueContinuation> cont;
                const QString nextWire = result.value(QStringLiteral("next")).toString();
                if (placement == QueuePlacement::Replace && !nextWire.isEmpty() && !subjectRef.key.isEmpty()) {
                    const auto seeded = m_extensions->seedDetailContinuationCursor(
                        m_dynamicQueueOwner, actionSession, subjectRef, subjectKind, 50, nextWire,
                        isStartRadio ? QJsonObject{} : result);
                    if (!seeded.isNull()) {
                        DynamicQueueContinuation c;
                        c.extensionId = extId;
                        c.connection = actionSession.connection;
                        c.detailRef = subjectRef;
                        c.detailKind = subjectKind;
                        c.nextCursor = seeded;
                        c.limit = 50;
                        c.kind = isStartRadio || result.value(QStringLiteral("is_dynamic")).toBool()
                            ? QStringLiteral("generated")
                            : result.value(QStringLiteral("collection_kind")).toString(QStringLiteral("unknown"));
                        cont = std::move(c);
                    }
                }
                if (isStartRadio && placement == QueuePlacement::Replace) {
                    const QString seed = MediaRef{extId, subjectRef.key}.toUri();
                    return reply(installServiceRadio(std::move(tracks), seed, actionSession, std::move(cont)));
                }
                submitTracks(std::move(tracks), placement, isPlayNow, std::move(cont));
            });
        return;
    }
    const auto action = checked->component.action;
    if (action == Enqueue) {
        enqueue(QueuePlacement::Append, false);
    } else if (action == PlayNext) {
        enqueue(QueuePlacement::Next, false);
    } else {
        const auto itemClass = classifyCataloguePlayItemClass(checked->item.kind, {}, false);
        const auto placement = resolvePlayPlacement(itemClass, intent, itemClass == PlayItemClass::Item);
        enqueue(placement, true);
    }
}

void AppCore::submitDirectCatalogueAction(ExtensionCatalogue::DirectActionSelection selection,
    std::function<void(QJsonObject)> reply, QString observedRevision, PlayIntent intent)
{
    using namespace ExtensionCatalogue;
    const auto reject = [reply](const QString &message) { reply({{QStringLiteral("error"), message}}); };
    if (m_shutdownStarted || !m_extensions) return reject(QStringLiteral("Catalogue runtime is unavailable."));

    const auto directRouting = serviceRouting();
    const auto trackFromItem = [directRouting](const Session &session, const Item &item) -> std::optional<Track> {
        return projectTrackFromItem(session.extension, session.connection.id, directRouting.get(), item, true);
    };

    const auto submitTracks = [this, reply, reject](QVector<Track> tracks, QueuePlacement placement,
                                                    bool play = false,
                                                    int startIndex = 0,
                                                    std::optional<DynamicQueueContinuation> continuation = {},
                                                    const QJsonObject &observed = {}, const QStringList &keys = {},
                                                    const QVector<qsizetype> &sourceRows = {}) {
        if (m_shutdownStarted) return reject(QStringLiteral("Runtime is shutting down."));
        if (tracks.isEmpty()) return reject(QStringLiteral("Selected items have no playable source."));
        if (placement == QueuePlacement::Replace && !m_queueSession->detachObservedQueue())
            return reject(QStringLiteral("Could not save the playlist draft."));
        if (placement != QueuePlacement::Replace) {
            if (!m_queueSession->hasObservedLink()) m_queueSession->markQueueAsSpontaneous();
            m_queueSession->setPlaylistMirrorSuppressed(true);
        }
        QScopedValueRollback setting(m_settingDynamicQueue, placement == QueuePlacement::Replace && continuation.has_value());
        auto receipt = submitQueueTracks(tracks, placement, play, startIndex);
        if (placement == QueuePlacement::Replace && !observed.isEmpty()) {
            m_queueSession->linkObserved(observed, keys, sourceRows);
        }
        m_queueSession->setPlaylistMirrorSuppressed(false);
        if (placement == QueuePlacement::Replace) {
            if (continuation && !m_player->queue().isEmpty()) {
                installDynamicQueueContinuation(std::move(*continuation));
            } else {
                clearDynamicQueueContinuation();
            }
        }
        receipt.insert(QStringLiteral("status"), ipcStatus());
        reply(receipt);
    };

    if (selection.action == QLatin1String("play_now")
        || selection.action == QLatin1String("play_next")
        || selection.action == QLatin1String("enqueue")) {
        const auto resolved = m_extensions->resolveDirectCatalogueItems(selection);
        if (!resolved || resolved->isEmpty())
            return reject(QStringLiteral("Selected items are stale or unavailable."));
        QVector<Track> tracks;
        tracks.reserve(resolved->size());
        int mappedStart = 0;
        QStringList occurrenceKeys;
        QVector<qsizetype> sourceRows;
        for (int i = 0; i < resolved->size(); ++i) {
            if (auto t = trackFromItem(selection.session, resolved->at(i))) {
                if (i == selection.startIndex) mappedStart = static_cast<int>(tracks.size());
                occurrenceKeys.append(resolved->at(i).occurrenceKey);
                sourceRows.append(i < selection.items.size() ? selection.items.at(i).row.value_or(-1) : -1);
                tracks.append(std::move(*t));
            }
        }
        const bool isPlayNow = selection.action == QLatin1String("play_now");
        QueuePlacement placement = QueuePlacement::Append;
        if (selection.action == QLatin1String("play_next")) {
            placement = QueuePlacement::Next;
        } else if (isPlayNow) {
            const bool isGenerated = selection.continuationDynamic
                || selection.collectionKind == QLatin1String("generated");
            const bool isPlaylistDetail = selection.detail
                && selection.continuationDetailKind == SubjectKind::Playlist;
            const bool isLikedCollection = !selection.detail
                && tracks.size() > 1
                && selection.continuationDestination.compare(QLatin1String("liked"), Qt::CaseInsensitive) == 0;
            const PlayItemClass itemClass = (isGenerated || isPlaylistDetail || isLikedCollection)
                ? PlayItemClass::Collection
                : PlayItemClass::Item;
            const bool singleTrack = tracks.size() == 1 && itemClass == PlayItemClass::Item;
            placement = resolvePlayPlacement(itemClass, intent, singleTrack);
        }
        std::optional<DynamicQueueContinuation> cont;
        if (placement == QueuePlacement::Replace && !selection.continuationNext.isNull()) {
            const auto forkedCursor = m_extensions->forkCatalogueCursor(
                m_dynamicQueueOwner, selection.route, selection.detail, selection.continuationNext);
            if (!forkedCursor.isNull()) {
                DynamicQueueContinuation c;
                c.extensionId = selection.session.extension;
                c.connection = selection.session.connection;
                c.destination = selection.continuationDestination;
                c.search = selection.continuationSearch;
                c.detailRef = selection.continuationDetailRef;
                c.detailKind = selection.continuationDetailKind;
                c.nextCursor = forkedCursor;
                c.limit = std::clamp(selection.continuationLimit, 1, 200);
                c.kind = selection.continuationDynamic ? QStringLiteral("generated") : selection.collectionKind;
                if (c.kind.isEmpty()) c.kind = QStringLiteral("unknown");
                cont = std::move(c);
            }
        }
        QJsonObject observed;
        if (placement == QueuePlacement::Replace && selection.detail && !observedRevision.isEmpty() && selection.continuationDetailRef
            && selection.continuationDetailKind == SubjectKind::Playlist) {
            const auto &ref = *selection.continuationDetailRef;
            const auto provider = ObservedPlayback::activeProvider(*directRouting, selection.session.extension);
            if (provider && provider->activeConnectionId == selection.session.connection.id)
                observed = ObservedPlaylists(m_stores.profile()).lookup(ref.service, provider->activeAccountId, ref.key);
            if (observed.value(QStringLiteral("extension")).toString() != selection.session.extension
                || observed.value(QStringLiteral("latest_observation")) != observedRevision)
                observed = {};
            if (cont && !observed.isEmpty() && cont->kind != QLatin1String("generated")) {
                cont->observedId = observed.value(QStringLiteral("id")).toString();
                cont->observedRevision = observedRevision;
                cont->observedSession = selection.session;
            }
            // A row coordinate proves identity only in the selected source revision.
            if (observed.value(QStringLiteral("revision")) != observedRevision && occurrenceKeys.contains(QString{}))
                observed = {};
        }
        submitTracks(std::move(tracks), placement, isPlayNow, mappedStart, std::move(cont), observed, occurrenceKeys, sourceRows);
        return;
    }

    const auto session = selection.session;
    const bool isStartRadio = selection.action == QLatin1String("start-radio");
    const bool isPlayCollection = selection.action == QLatin1String("play-collection");
    const Reference subjectRef = selection.items.isEmpty() ? Reference{} : selection.items.first().subject;
    SubjectKind subjectKind = (subjectRef.item == QLatin1String("release")
                               || subjectRef.item == QLatin1String("release_group")
                               || subjectRef.item == QLatin1String("album"))
        ? SubjectKind::Release
        : (subjectRef.item == QLatin1String("artist")
               ? SubjectKind::Artist
               : ((subjectRef.item == QLatin1String("recording") || subjectRef.item == QLatin1String("track"))
                      ? SubjectKind::Recording
                      : SubjectKind::Playlist));
    bool publicArt = false;
    std::optional<ExtensionCatalogue::Artwork> subjectArtwork;
    if (const auto resolvedSubject = m_extensions->resolveDirectCatalogueItems(selection);
        resolvedSubject && !resolvedSubject->isEmpty()) {
        subjectKind = resolvedSubject->first().kind;
        subjectArtwork = resolvedSubject->first().artwork;
        const auto routing = serviceRouting();
        publicArt = isEffectivePublicCatalogueSource(*routing, session.extension, resolvedSubject->first().source)
            && isPublicCatalogueSubject(routing->declaredServices(session.extension), resolvedSubject->first());
    } else if (selection.detail) {
        subjectKind = selection.continuationDetailKind;
    }
    m_extensions->invokeDirectCatalogueAction(std::move(selection),
        [this, submitTracks, reply, isStartRadio, isPlayCollection, session, subjectRef, subjectKind,
         subjectArtwork, publicArt, intent,
         revision = m_player->queueRevision(), playing = m_player->currentOccurrenceId(),
         extId = session.extension, connId = session.connection.id](QJsonObject result) {
            if (isStartRadio && (m_shutdownStarted || revision != m_player->queueRevision()
                || playing != m_player->currentOccurrenceId()))
                return reply({{QStringLiteral("error"), QStringLiteral("Queue changed before radio started.")}});
            const auto queue = result.value(QStringLiteral("queue"));
            const bool isEnqueue = queue == QLatin1String("enqueue");
            const bool isPlayNext = queue == QLatin1String("play-next");
            const bool isPlayNow = queue == QLatin1String("play-now");
            if (!isEnqueue && !isPlayNext && !isPlayNow) return reply(std::move(result));
            const auto rawItems = result.value(QStringLiteral("items")).toArray();
            if (rawItems.isEmpty()) return reply({{QStringLiteral("error"), QStringLiteral("Extension returned no playable tracks.")}});
            QVector<Track> tracks;
            tracks.reserve(rawItems.size());
            const auto actionRouting = serviceRouting();
            for (const auto &entry : rawItems) {
                const auto obj = entry.toObject();
                const QString itemKey = obj.value(QStringLiteral("item")).toString();
                Track track;
                track.title = obj.value(QStringLiteral("title")).toString().trimmed();
                if (itemKey.isEmpty() || track.title.isEmpty()) continue;
                track.path = MediaRef{extId, itemKey}.toUri();
                const QString itemScope = obj.value(QStringLiteral("scope")).toString().trimmed();
                const QString itemService = obj.value(QStringLiteral("service")).toString().trimmed();
                const QString itemListing = obj.value(QStringLiteral("listing")).toString().trimmed();
                if (!itemListing.isEmpty()) track.extensionListingId = itemListing;
                applyEffectiveActionItemScope(track, actionRouting.get(), extId, connId,
                                              itemScope, itemService, itemKey, itemListing);
                track.artistName = obj.value(QStringLiteral("artist")).toString().trimmed();
                track.albumArtistName = obj.value(QStringLiteral("album_artist")).toString().trimmed();
                track.albumTitle = obj.value(QStringLiteral("album")).toString().trimmed();
                track.date = obj.value(QStringLiteral("date")).toString().trimmed();
                track.codec = obj.value(QStringLiteral("codec")).toString().trimmed();
                track.durationMs = std::max<qint64>(0, obj.value(QStringLiteral("duration_ms")).toInteger());
                track.trackNumber = std::max(0, obj.value(QStringLiteral("track_number")).toInt());
                track.discNumber = std::max(0, obj.value(QStringLiteral("disc_number")).toInt());
                track.sampleRateHz = std::max(0, obj.value(QStringLiteral("sample_rate_hz")).toInt());
                track.bitDepth = std::max(0, obj.value(QStringLiteral("bit_depth")).toInt());
                track.channels = std::max(0, obj.value(QStringLiteral("channels")).toInt());
                const QString likeStatus = obj.value(QStringLiteral("like_status")).toString().trimmed().toLower();
                if (likeStatus == QLatin1String("like") || likeStatus == QLatin1String("dislike")
                    || likeStatus == QLatin1String("indifferent")) {
                    track.extensionLikeStatus = likeStatus;
                }
                track.extensionAlbumKey = obj.value(QStringLiteral("album_key")).toString().trimmed();
                track.extensionArtistKey = obj.value(QStringLiteral("artist_key")).toString().trimmed();
                const QString isrc = obj.value(QStringLiteral("isrc")).toString().trimmed();
                if (!isrc.isEmpty() && isrc.size() <= 32 && !isrc.contains(QLatin1String("://")))
                    track.isrc = isrc;
                if (const auto art = obj.value(QStringLiteral("artwork")).toObject(); !art.isEmpty()) {
                    track.extensionArtworkRef = art.value(QStringLiteral("ref")).toString();
                    track.extensionArtworkSha256 = art.value(QStringLiteral("sha256")).toString();
                    track.extensionArtworkWidth = std::max(0, art.value(QStringLiteral("w")).toInt());
                    track.extensionArtworkHeight = std::max(0, art.value(QStringLiteral("h")).toInt());
                    track.extensionArtworkProvisional = art.value(QStringLiteral("provisional")).isBool()
                        && art.value(QStringLiteral("provisional")).toBool();
                }
                if (isPlayCollection && subjectKind == SubjectKind::Release && subjectArtwork) {
                    applyReleaseArtwork(track, subjectRef.key, publicArt, *subjectArtwork);
                }
                tracks.append(std::move(track));
            }
            QueuePlacement placement = QueuePlacement::Append;
            if (isPlayNext) {
                placement = QueuePlacement::Next;
            } else if (isPlayNow) {
                if (isStartRadio) {
                    placement = QueuePlacement::Replace;
                } else {
                    const auto itemClass = classifyCataloguePlayItemClass(
                        subjectKind,
                        result.value(QStringLiteral("collection_kind")).toString(),
                        result.value(QStringLiteral("is_dynamic")).toBool());
                    placement = resolvePlayPlacement(itemClass, intent,
                                                     tracks.size() == 1 && itemClass == PlayItemClass::Item);
                }
            }
            std::optional<DynamicQueueContinuation> cont;
            const QString nextWire = result.value(QStringLiteral("next")).toString();
            if (placement == QueuePlacement::Replace && !nextWire.isEmpty() && !subjectRef.key.isEmpty()) {
                const auto seeded = m_extensions->seedDetailContinuationCursor(
                    m_dynamicQueueOwner, session, subjectRef, subjectKind, 50, nextWire,
                    isStartRadio ? QJsonObject{} : result);
                if (!seeded.isNull()) {
                    DynamicQueueContinuation c;
                    c.extensionId = extId;
                    c.connection = session.connection;
                    c.detailRef = subjectRef;
                    c.detailKind = subjectKind;
                    c.nextCursor = seeded;
                    c.limit = 50;
                    c.kind = isStartRadio || result.value(QStringLiteral("is_dynamic")).toBool()
                        ? QStringLiteral("generated")
                        : result.value(QStringLiteral("collection_kind")).toString(QStringLiteral("unknown"));
                    cont = std::move(c);
                }
            }
            if (isStartRadio && placement == QueuePlacement::Replace) {
                const QString seed = MediaRef{extId, subjectRef.key}.toUri();
                return reply(installServiceRadio(std::move(tracks), seed, session, std::move(cont)));
            }
            submitTracks(std::move(tracks), placement, isPlayNow, 0, std::move(cont));
        });
}


std::expected<AppCore::ExtensionAdmission, QString> AppCore::prepareExtensionAdmission(Track track)
{
    using namespace muzaiten::domain;
    if (m_shutdownStarted || !m_selectedHistory || !m_catalogueOwner)
        return std::unexpected(QStringLiteral("Core extension track admission is unavailable"));

    const auto routing = serviceRouting();
    std::optional<MediaRef> ref;
    ServiceRouteResult route;
    if (track.hasServiceSource()) {
        route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
        if (route.status == ServiceRouteResult::Status::Routed) ref = MediaRef::fromUri(route.uri);
    }
    if (!ref) ref = MediaRef::fromUri(track.path);
    if (!ref) return std::unexpected(QStringLiteral("Track is not a valid extension media item"));
    track.path = ref->toUri();

    const auto core = CoreStore::open(m_selectedHistory->corePath());
    if (!core) return std::unexpected(QStringLiteral("Core store is unavailable"));
    const auto match = resolveExtensionObservation(*core, *routing, track);
    if (match.collisionRefused) return std::unexpected(QStringLiteral("observation_identity_collision"));

    auto owner = extensionTrackOwnerKey(track, routing.get(), &route);
    if (match.found()) {
        using enum ExtensionCatalogue::ObservationScope;
        if (match.scope == Public) {
            if (!owner || !owner->valid()) {
                owner = ExtensionTrackOwnerKey{track.path, Public, ref->extensionId, {}};
            }
        } else if (!owner || owner->isPublic()) {
            Track accountTrack = track;
            accountTrack.extensionListing.reset();
            if (accountTrack.extensionConnectionId.isEmpty() && !match.account.isEmpty()
                && match.account != QLatin1String("media")
                && match.account != ExtensionCatalogue::extensionOwnerAccountToken) {
                accountTrack.extensionConnectionId = match.account;
            }
            owner = extensionTrackOwnerKey(accountTrack, routing.get());
        }
        assignExtensionIdentity(track, &*core, match.recordingId, match.listingId);
        return ExtensionAdmission{std::move(track), std::move(owner), {}};
    }
    if (track.localCatalogue && !track.localCatalogue->recording.isEmpty()) {
        const auto recording = track.localCatalogue->recording.toStdString();
        if (const auto held = core->find(recording); held && *held) {
            assignExtensionIdentity(track, &*core, recording, track.extensionListingId.toStdString());
            return ExtensionAdmission{std::move(track), std::move(owner), {}};
        }
    }
    if (!m_extensions) return std::unexpected(QStringLiteral("Extension host is unavailable"));
    auto prepared = m_extensions->prepareExtensionTrackObservation(track);
    if (!prepared) return std::unexpected(prepared.error());
    if (const auto *selection = prepared->selection()) {
        const auto scope = selection->effectiveScope();
        owner = ExtensionTrackOwnerKey{track.path, scope, ref->extensionId,
            scope == ExtensionCatalogue::ObservationScope::Public ? QString{} : selection->subjectIdentity().account};
    }
    return ExtensionAdmission{std::move(track), std::move(owner), std::move(*prepared)};
}

void AppCore::patchAdmittedExtensionTrack(const ExtensionAdmission &admission)
{
    if (m_player && admission.owner && admission.owner->valid() && admission.track.localCatalogue)
        m_player->patchExtensionIdentity(*admission.owner, *admission.track.localCatalogue, admission.track.extensionListingId);
}

void AppCore::admitExtensionTracks(QObject *requester, QVector<Track> tracks, LocalFileAdmissionReply reply,
    std::function<bool()> cancelled)
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;
    const QPointer<QObject> interest(requester ? requester : this);
    auto failImmediate = [interest, &reply](const QString &message) {
        if (interest && reply) reply({{}, message});
    };
    if (m_shutdownStarted || !m_selectedHistory || !m_catalogueOwner) {
        failImmediate(QStringLiteral("Core extension track admission is unavailable"));
        return;
    }
    if (tracks.isEmpty()) {
        if (interest && reply) reply({});
        return;
    }
    if (tracks.size() > 5000) {
        failImmediate(QStringLiteral("Too many extension tracks requested for admission"));
        return;
    }

    struct State {
        QVector<Track> tracks;
        QVector<LocalFileAdmissionItem> items;
        qsizetype next = 0;
        std::function<bool()> cancelled;
        LocalFileAdmissionReply reply;
        QPointer<QObject> interest;
        std::optional<DomainRequest> activeRequest;
        QMetaObject::Connection cancelWatcher;
        ~State() {
            if (cancelWatcher) QObject::disconnect(cancelWatcher);
        }
    };
    auto state = std::make_shared<State>();
    state->tracks = std::move(tracks);
    state->items.resize(state->tracks.size());
    state->cancelled = std::move(cancelled);
    state->reply = std::move(reply);
    state->interest = interest;

    auto step = std::make_shared<std::function<void()>>();
    std::weak_ptr<std::function<void()>> weakStep = step;
    auto finish = [state, weakStep](LocalFileAdmissionResult res) {
        if (state->cancelWatcher) {
            QObject::disconnect(state->cancelWatcher);
            state->cancelWatcher = {};
        }
        state->activeRequest.reset();
        auto done = std::move(state->reply);
        auto reqInterest = state->interest;
        if (auto live = weakStep.lock()) {
            *live = nullptr;
        }
        if (reqInterest && done) {
            done(std::move(res));
        }
    };

    *step = [this, state, weakStep, finish]() {
        const auto isCancelled = [&]() {
            return m_shutdownStarted || (state->cancelled && state->cancelled());
        };
        if (isCancelled()) {
            finish({{}, QStringLiteral("Cancelled")});
            return;
        }
        while (state->next < state->tracks.size()) {
            if (isCancelled()) {
                finish({{}, QStringLiteral("Cancelled")});
                return;
            }
            const qsizetype idx = state->next++;
            state->items[idx].path = state->tracks.at(idx).path;
            auto prepared = prepareExtensionAdmission(state->tracks.at(idx));
            if (isCancelled()) {
                finish({{}, QStringLiteral("Cancelled")});
                return;
            }
            if (!prepared) {
                state->items[idx].error = prepared.error();
                continue;
            }
            if (!prepared->command) {
                patchAdmittedExtensionTrack(*prepared);
                state->items[idx].track = std::move(prepared->track);
                continue;
            }
            auto liveStep = weakStep.lock();
            CoreCommand command{QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                std::move(*prepared->command), {}};
            prepared->command.reset();
            const auto sent = m_catalogueOwner->submit(this, std::move(command),
                [this, state, liveStep, finish, idx, prepared = std::move(*prepared)](CoreResult<CoreCommandOutcome> outcome) mutable {
                    if (state->cancelWatcher) {
                        QObject::disconnect(state->cancelWatcher);
                        state->cancelWatcher = {};
                    }
                    state->activeRequest.reset();
                    if (m_shutdownStarted || (state->cancelled && state->cancelled())) {
                        finish({{}, QStringLiteral("Cancelled")});
                        return;
                    }
                    if (!outcome) {
                        state->items[idx].error = QString::fromStdString(outcome.error().detail);
                    } else if (!outcome->observation || outcome->observation->subject.empty()) {
                        state->items[idx].error = QStringLiteral("Extension recording was not returned after admission");
                    } else if (const auto admittedCore = CoreStore::open(m_selectedHistory->corePath())) {
                        const auto &obs = *outcome->observation;
                        assignExtensionIdentity(prepared.track, &*admittedCore, obs.subject, obs.listing);
                        patchAdmittedExtensionTrack(prepared);
                        state->items[idx].track = std::move(prepared.track);
                    } else {
                        state->items[idx].error = QStringLiteral("Core store is unavailable");
                    }
                    if (liveStep && *liveStep) (*liveStep)();
                });
            if (!sent) {
                state->items[idx].error = QString::fromStdString(sent.error().detail);
                continue;
            }
            state->activeRequest = *sent;
            if (state->cancelled) {
                if (state->cancelled()) {
                    state->activeRequest->cancel();
                } else if (m_player != nullptr) {
                    state->cancelWatcher = QObject::connect(m_player, &PlayerCore::queueChanged, this, [state]() {
                        if (state->activeRequest && state->cancelled && state->cancelled()) {
                            state->activeRequest->cancel();
                        }
                    });
                }
            }
            return;
        }
        finish({std::move(state->items), {}});
    };
    (*step)();
}

void AppCore::admitLocalFiles(QObject *requester, QStringList paths, LocalFileAdmissionReply reply,
    std::function<bool()> cancelled)
{
    using namespace muzaiten::domain;
    const QPointer<QObject> interest(requester ? requester : this);
    auto failImmediate = [interest, &reply](const QString &message) {
        if (interest && reply) reply({{}, message});
    };
    if (m_shutdownStarted || !m_selectedHistory || !m_catalogueOwner) {
        failImmediate(QStringLiteral("Core local file admission is unavailable"));
        return;
    }
    if (paths.isEmpty()) {
        if (interest && reply) reply({});
        return;
    }
    if (paths.size() > 5000) {
        failImmediate(QStringLiteral("Too many local files requested for admission"));
        return;
    }

    struct PreparedItem {
        QString requestedPath{};
        QString cleanedPath{};
        std::optional<Track> resolvedTrack{};
        std::optional<AdmitAdHocLocalFile> command{};
        std::optional<Track> readTrack{};
        QString error{};
    };

    ++m_activeAdHocAdmissions;
    auto shutdownCancel = m_adHocAdmissionCancel;
    const auto isCancelled = [shutdownCancel, cancelled = std::move(cancelled)]() {
        return (shutdownCancel && shutdownCancel->load(std::memory_order_acquire))
            || (cancelled && cancelled());
    };
    auto finishRequest = [this, interest, reply = std::move(reply)](LocalFileAdmissionResult result) mutable {
        Q_ASSERT(m_activeAdHocAdmissions > 0);
        if (--m_activeAdHocAdmissions == 0) {
            if (auto drained = std::exchange(m_adHocAdmissionsDrained, {})) drained();
        }
        if (interest && reply) reply(std::move(result));
    };

    const auto corePath = m_selectedHistory->corePath();
    const auto enabledRoots = LocalCatalogue::configuredLocalRoots(*m_database, {});

    auto prepared = std::make_shared<std::vector<PreparedItem>>();
    prepared->reserve(static_cast<std::size_t>(paths.size()));
    for (const QString &path : paths) {
        PreparedItem item;
        item.requestedPath = path;
        prepared->push_back(std::move(item));
    }

    auto readWitness = [](const std::string &native,
                          const std::optional<std::vector<std::string>> &roots,
                          QString &error) -> std::optional<ScanReadWitness> {
        const open_how how{O_PATH | O_CLOEXEC, 0, RESOLVE_NO_SYMLINKS};
        const int fd = static_cast<int>(syscall(SYS_openat2, AT_FDCWD, native.c_str(), &how, sizeof how));
        if (fd < 0) {
            const int err = errno;
            error = LocalFileError::classifyOpenError(err, native, roots);
            return std::nullopt;
        }
        struct stat info{};
        const auto witness = ::fstat(fd, &info) == 0 ? scanReadWitness(info) : std::nullopt;
        ::close(fd);
        if (!witness || witness->signature.size <= 0) {
            error = LocalFileError::unreadableRegularFileReason();
            return std::nullopt;
        }
        return witness;
    };

    auto applyPersonalRating = [](const CoreStore &core, const CoreInstallation &install,
                                  Track &track, const std::string &subject) {
        if (subject.empty()) return;
        const std::array subjects{subject};
        const auto views = core.personalViews(install.listener, subjects, {});
        if (!views || views->empty()) return;
        const auto &rating = views->front().active;
        if (rating.state == PersonalState::Unobserved) {
            track.hasUserRating = false;
        } else {
            track.hasUserRating = rating.state == PersonalState::Set || rating.state == PersonalState::Cleared;
            track.effectiveRating0To100 = rating.score ? static_cast<int>(*rating.score) : Rating::unset;
        }
        const auto &pref = views->front().preference;
        LocalCatalogue::applyActivePreference(track, ActivePreference{pref.state, pref.value});
    };

    (void)QtConcurrent::run([this, life = QPointer(this), corePath, enabledRoots, prepared,
                             isCancelled, readWitness, applyPersonalRating,
                             finishRequest = std::move(finishRequest)]() mutable {
        std::optional<CoreStore> core;
        std::optional<CoreInstallation> install;
        if (auto opened = CoreStore::open(corePath)) {
            if (auto inst = opened->installation()) {
                install = std::move(*inst);
                core.emplace(std::move(*opened));
            }
        }
        TagReader reader;
        for (auto &item : *prepared) {
            if (isCancelled()) break;
            if (item.requestedPath.isEmpty() || TrackJson::publicPath(item.requestedPath) != item.requestedPath
                || isExtensionMedia(item.requestedPath)) {
                item.error = QStringLiteral("invalid local file path.");
                continue;
            }
            const QString cleaned = QDir::cleanPath(QFileInfo(item.requestedPath).absoluteFilePath());
            if (cleaned.isEmpty() || !cleaned.startsWith(u'/') || cleaned.startsWith(QLatin1String("//"))
                || cleaned.contains(QChar::Null)) {
                item.error = QStringLiteral("invalid local file path.");
                continue;
            }
            const std::string native = QFile::encodeName(cleaned).toStdString();
            if (native.empty() || native.size() > 4096 || LocalCatalogue::representablePath(native) != cleaned) {
                item.error = QStringLiteral("file path isn't supported.");
                continue;
            }
            item.cleanedPath = cleaned;
            const auto witness = readWitness(native, enabledRoots, item.error);
            if (!witness) continue;

            if (core && install) {
                Track matched;
                const auto lookup = core->visitLocalCatalogueFile(native, enabledRoots,
                    [&](const LocalDirectoryFile &capture,
                        const std::vector<LocalCatalogueFile::Membership> &memberships) {
                        if (capture.pending || capture.archive.empty() || capture.observed != *witness) return;
                        matched = LocalCatalogue::projectLocalFile(capture, cleaned).first;
                        auto &identity = matched.localCatalogue.emplace();
                        const QString observedRec = QString::fromUtf8(capture.recording.data(), capture.recording.size());
                        identity.observedRecording = observedRec;
                        if (!memberships.empty()) {
                            identity.recording = QString::fromStdString(memberships.front().recording);
                            identity.canonicalRecording = QString::fromStdString(memberships.front().canonicalRecording);
                        } else if (!observedRec.isEmpty()) {
                            identity.recording = observedRec;
                            if (const auto canon = core->canonical(AliasRelation::SameAs, capture.recording))
                                identity.canonicalRecording = QString::fromStdString(canon->canonical);
                            else
                                identity.canonicalRecording = observedRec;
                        }
                        if (!identity.recording.isEmpty()) {
                            const auto subject = !identity.canonicalRecording.isEmpty()
                                ? identity.canonicalRecording.toStdString()
                                : identity.recording.toStdString();
                            applyPersonalRating(*core, *install, matched, subject);
                        }
                    });
                if (lookup && *lookup == LocalCatalogueFileLookup::Matched && matched.localFile
                    && matched.localCatalogue && !matched.localCatalogue->recording.isEmpty()) {
                    item.resolvedTrack = std::move(matched);
                    continue;
                }
            }

            Track readTrack;
            MetadataBlob::FullMetadata fullMetadata;
            const auto observed = reader.readObserved(
                native, witness->signature, readTrack, fullMetadata, /*rejectSymlinkAncestors=*/true);
            if (!observed || !readTrack.scanError.isEmpty()
                || (readTrack.sampleRateHz <= 0 && readTrack.channels <= 0)) {
                item.error = !readTrack.scanError.isEmpty()
                    ? readTrack.scanError : QStringLiteral("file isn't playable audio.");
                continue;
            }
            const auto encoded = MetadataBlob::encode(fullMetadata);
            constexpr qsizetype maxArchiveBytes = 256 * 1024;
            if (encoded.data.isEmpty() || encoded.data.size() > maxArchiveBytes || encoded.rawSize > maxArchiveBytes) {
                item.error = QStringLiteral("file metadata is too large.");
                continue;
            }
            readTrack.path = cleaned;
            readTrack.parentDir = QFileInfo(cleaned).absolutePath();
            readTrack.filename = QFileInfo(cleaned).fileName();
            readTrack.fileSize = observed->signature.size;
            readTrack.fileMtime = observed->signature.mtimeSeconds;
            readTrack.fullMetadataBlob = encoded.data;
            readTrack.fullMetadataRawSize = encoded.rawSize;
            readTrack.missing = false;
            readTrack.scanError.clear();
            const auto adHocProof = binding::readAdHocContentProof(native, *observed);
            item.command.emplace(AdmitAdHocLocalFile{native, *observed, FileTagCapture(readTrack), enabledRoots, adHocProof});
            item.readTrack = std::move(readTrack);
        }

        core.reset();
        if (!life) return;
        QMetaObject::invokeMethod(life.data(), [this, life, corePath, prepared, isCancelled,
                                              applyPersonalRating,
                                              finishRequest = std::move(finishRequest)]() mutable {
            if (!life) return;
            if (m_shutdownStarted || !m_catalogueOwner || isCancelled()) {
                finishRequest({{}, QStringLiteral("Ad-hoc file admission cancelled")});
                return;
            }
            auto finishHolder = std::make_shared<decltype(finishRequest)>(std::move(finishRequest));
            auto pump = std::make_shared<std::function<void(std::size_t, int)>>();
            *pump = [this, life, corePath, prepared, isCancelled, applyPersonalRating,
                     finishHolder, pump](std::size_t index, int busyRetries) mutable {
                if (!life) return;
                if (m_shutdownStarted || !m_catalogueOwner || isCancelled()) {
                    (*finishHolder)({{}, QStringLiteral("Ad-hoc file admission cancelled")});
                    *pump = {};
                    return;
                }
                while (index < prepared->size() && !(*prepared)[index].command) {
                    ++index;
                }
                if (index >= prepared->size()) {
                    std::optional<CoreStore> hydrateCore;
                    std::optional<CoreInstallation> hydrateInstall;
                    if (auto opened = CoreStore::open(corePath)) {
                        if (auto inst = opened->installation()) {
                            hydrateInstall = std::move(*inst);
                            hydrateCore.emplace(std::move(*opened));
                        }
                    }
                    LocalFileAdmissionResult out;
                    out.items.reserve(static_cast<qsizetype>(prepared->size()));
                    for (auto &item : *prepared) {
                        if (item.resolvedTrack && item.resolvedTrack->localCatalogue && hydrateCore && hydrateInstall
                            && item.command) {
                            const auto &cat = *item.resolvedTrack->localCatalogue;
                            const auto subject = !cat.canonicalRecording.isEmpty()
                                ? cat.canonicalRecording.toStdString()
                                : cat.recording.toStdString();
                            applyPersonalRating(*hydrateCore, *hydrateInstall, *item.resolvedTrack, subject);
                        }
                        out.items.push_back({item.requestedPath, std::move(item.resolvedTrack), std::move(item.error)});
                    }
                    (*finishHolder)(std::move(out));
                    *pump = {};
                    return;
                }

                auto &item = (*prepared)[index];
                CoreCommand cmd{QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(), *item.command, {}};
                const auto sent = m_catalogueOwner->submit(this, std::move(cmd),
                    [life, prepared, index, pump](CoreResult<CoreCommandOutcome> outcome) {
                        if (!life) return;
                        auto &slot = (*prepared)[index];
                        if (!outcome || !outcome->adHocFile) {
                            slot.error = !outcome
                                ? QString::fromStdString(outcome.error().detail)
                                : QStringLiteral("Ad-hoc file admission did not return an identity");
                        } else {
                            const auto &admitted = *outcome->adHocFile;
                            Track hydrated = *slot.readTrack;
                            hydrated.missing = false;
                            hydrated.scanError.clear();
                            hydrated.localFile = LocalFileIdentity{
                                QString::fromStdString(admitted.file),
                                admitted.version,
                                admitted.witness,
                                !admitted.managed,
                            };
                            auto &cat = hydrated.localCatalogue.emplace();
                            cat.recording = QString::fromStdString(admitted.recording);
                            cat.canonicalRecording = QString::fromStdString(admitted.canonicalRecording);
                            cat.observedRecording = cat.recording;
                            slot.resolvedTrack = std::move(hydrated);
                        }
                        if (*pump) (*pump)(index + 1, 0);
                    });
                if (!sent) {
                    if (sent.error().code == CoreErrorCode::Busy && busyRetries < 40) {
                        QTimer::singleShot(15, this, [life, index, busyRetries, pump] {
                            if (life && *pump) (*pump)(index, busyRetries + 1);
                        });
                        return;
                    }
                    item.error = QString::fromStdString(sent.error().detail);
                    if (*pump) (*pump)(index + 1, 0);
                }
            };
            (*pump)(0, 0);
        }, Qt::QueuedConnection);
    });
}


void AppCore::enrichExtensionTrackObservation(const Track &track)
{
    using namespace muzaiten::domain;
    if (m_shutdownStarted || !track.hasServiceSource()) return;
    Track routed = track;
    const auto routing = serviceRouting();
    const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
    const bool explicitPublicListing = routed.extensionListing && !routed.extensionListing->accountScoped;
    if (route.status == ServiceRouteResult::Status::Routed && !route.uri.isEmpty()) {
        routed.path = route.uri;
        if (!explicitPublicListing && routed.extensionConnectionId.isEmpty() && !route.connectionId.isEmpty())
            routed.extensionConnectionId = route.connectionId;
    }
    if (!isExtensionMedia(routed.path)) return;
    // Playback metadata backfill can originate from an account-authenticated stream resolution;
    // never prime a public cache key from it, and resolve public catalogue enrichment display
    // through the fail-closed Shared helper.
    if (!explicitPublicListing) {
        rememberExtensionTrackMetadata(routed);
    }
    if (!m_selectedHistory || !m_catalogueOwner || !m_extensions) return;

    const auto ref = MediaRef::fromUri(routed.path);
    const auto core = CoreStore::open(m_selectedHistory->corePath());
    if (!core) return;

    const auto ownerForDisplay = extensionTrackOwnerKey(routed, routing.get(), &route);
    const auto display = (explicitPublicListing || (ownerForDisplay && ownerForDisplay->isPublic()))
        ? sharedExtensionDisplayFields(routed, &*core, routing.get(), m_extensions->publicMetadataCacheLookup())
        : routed.persistedDisplayFields(Track::Destination::Private);

    const auto patchHeldIdentity = [&](const std::string &recordingId, const std::string &listingId,
                                       const std::optional<ExtensionTrackOwnerKey> &patchOwnerKey) {
        if (!m_player || recordingId.empty() || !patchOwnerKey || !patchOwnerKey->valid()) return;
        const QString observed = QString::fromStdString(recordingId);
        QString canonical = observed;
        if (const auto canon = core->canonical(AliasRelation::SameAs, recordingId);
            canon && !canon->canonical.empty()) {
            canonical = QString::fromStdString(canon->canonical);
        }
        LocalCatalogueIdentity identity;
        identity.recording = observed;
        identity.observedRecording = observed;
        identity.canonicalRecording = canonical;
        m_player->patchExtensionIdentity(*patchOwnerKey, identity, QString::fromStdString(listingId));
    };

    const auto existing = resolveExtensionObservation(*core, *routing, routed);
    if (existing.collisionRefused) return;

    std::string heldRecordingId;
    std::string heldListingId;
    std::optional<ExtensionTrackOwnerKey> heldOwnerKey = extensionTrackOwnerKey(routed, routing.get(), &route);
    if (existing.found()) {
        heldRecordingId = existing.recordingId;
        heldListingId = existing.listingId;
        if (ref) {
            if (existing.scope == ExtensionCatalogue::ObservationScope::Public) {
                if (!heldOwnerKey || !heldOwnerKey->valid()) {
                    heldOwnerKey = ExtensionTrackOwnerKey{routed.path, ExtensionCatalogue::ObservationScope::Public, ref->extensionId, {}};
                }
            } else if (!heldOwnerKey || heldOwnerKey->isPublic()) {
                Track acctTrack = routed;
                acctTrack.extensionListing.reset();
                if (acctTrack.extensionConnectionId.isEmpty() && !existing.account.isEmpty()
                    && existing.account != QLatin1String("media")
                    && existing.account != ExtensionCatalogue::extensionOwnerAccountToken) {
                    acctTrack.extensionConnectionId = existing.account;
                }
                heldOwnerKey = extensionTrackOwnerKey(acctTrack, routing.get());
            }
        }
        patchHeldIdentity(heldRecordingId, heldListingId, heldOwnerKey);
    } else if (routed.localCatalogue && !routed.localCatalogue->recording.isEmpty()) {
        const std::string recId = routed.localCatalogue->recording.toStdString();
        if (const auto found = core->find(recId); found && *found) {
            heldRecordingId = recId;
            heldListingId = routed.extensionListingId.toStdString();
            patchHeldIdentity(heldRecordingId, heldListingId, heldOwnerKey);
        }
    }

    if (explicitPublicListing && track.hasAccountDisplayMetadata()
        && display.title.isEmpty() && display.artistName.isEmpty() && routed.date.isEmpty()
        && routed.isrc.isEmpty() && display.durationMs <= 0) {
        return;
    }

    auto prepared = m_extensions->prepareExtensionTrackObservation(routed);
    if (!prepared) return;

    const auto *sel = prepared->selection();
    if (!sel) return;
    const bool accountObservation = sel->effectiveScope() == ExtensionCatalogue::ObservationScope::Account;
    const auto accountAuthorizedFor = [&](const std::string &recordingId) -> bool {
        if (!accountObservation) return true;
        if (recordingId.empty()) return false;
        const auto owned = core->accountOwnsSubject(
            sel->subjectIdentity().extension.toStdString(),
            sel->subjectIdentity().account.toStdString(),
            recordingId);
        return owned && *owned;
    };
    if (!heldRecordingId.empty()) {
        // Reuse an authorized held pair (legacy row or held listing) without minting a fresh coordinate.
        // Account observations write metadata only onto subjects owned by that account; reusing a held
        // recording does not authorize attaching account metadata onto a public subject.
        if (accountObservation && !accountAuthorizedFor(heldRecordingId)) return;
        const auto canonHeld = core->canonical(AliasRelation::SameAs, heldRecordingId);
        const std::string heldCanon = (canonHeld && !canonHeld->canonical.empty())
            ? canonHeld->canonical : heldRecordingId;
        const auto resolveTarget = [&](const ExtensionCatalogue::ObservationIdentity &coord) -> std::optional<std::string> {
            if (const auto direct = core->observationIdentity(coord); direct && *direct) return *direct;
            if (coord.scope == ExtensionCatalogue::ObservationScope::Account) {
                const auto pubCoord = ExtensionCatalogue::ObservationIdentity::publicCoordinate(coord.ref, coord.recordKind);
                if (pubCoord.valid()) {
                    if (const auto pub = core->observationIdentity(pubCoord); pub && *pub) return *pub;
                }
            }
            return std::nullopt;
        };
        const auto sameCanonical = [&](std::string_view a, std::string_view b) -> bool {
            if (a == b) return true;
            const auto ca = core->canonical(AliasRelation::SameAs, a);
            const auto cb = core->canonical(AliasRelation::SameAs, b);
            return ca && cb && !ca->canonical.empty() && ca->canonical == cb->canonical;
        };
        const auto subObs = resolveTarget(sel->subjectIdentity());
        std::string subCanon;
        if (subObs && !subObs->empty()) {
            const auto canonSub = core->canonical(AliasRelation::SameAs, *subObs);
            subCanon = (canonSub && !canonSub->canonical.empty()) ? canonSub->canonical : *subObs;
        }
        const bool subjectConflictsWithHeld = !subCanon.empty() && subCanon != heldCanon;
        bool allowed = false;
        if (const auto listId = sel->listingIdentity(); listId && !subjectConflictsWithHeld) {
            const auto listObs = resolveTarget(*listId);
            if (listObs && !listObs->empty()
                && (heldListingId.empty() || sameCanonical(*listObs, heldListingId))) {
                const auto listRec = core->recordingForHeldListing(*listObs);
                if (listRec && *listRec && !(*listRec)->empty()
                    && (*listRec == heldRecordingId || *listRec == heldCanon)) {
                    allowed = true;
                }
            }
        }
        if (!allowed && !subCanon.empty() && subCanon == heldCanon) {
            if (const auto listId = sel->listingIdentity()) {
                const auto listObs = resolveTarget(*listId);
                if (listObs && !listObs->empty()
                    && (heldListingId.empty() || sameCanonical(*listObs, heldListingId))) {
                    allowed = true;
                }
            } else {
                allowed = true;
            }
        }
        if (!allowed && sel->effectiveScope() == ExtensionCatalogue::ObservationScope::Public && !subCanon.empty()) {
            allowed = true;
        }
        if (!allowed) return;
    } else if (accountObservation) {
        if (const auto listId = sel->listingIdentity()) {
            if (const auto listObs = core->observationIdentity(*listId);
                listObs && *listObs && !(*listObs)->empty()) {
                if (const auto listRec = core->recordingForHeldListing(**listObs);
                    listRec && *listRec && !(*listRec)->empty() && !accountAuthorizedFor(**listRec)) {
                    return;
                }
            }
        }
        if (const auto subObs = core->observationIdentity(sel->subjectIdentity());
            subObs && *subObs && !(*subObs)->empty() && !accountAuthorizedFor(**subObs)) {
            return;
        }
    }

    std::optional<ExtensionTrackOwnerKey> enrichOwner = heldOwnerKey;
    if (sel && ref) {
        const auto scope = sel->effectiveScope();
        enrichOwner = ExtensionTrackOwnerKey{
            routed.path,
            scope,
            ref->extensionId,
            scope == ExtensionCatalogue::ObservationScope::Public ? QString{} : sel->subjectIdentity().account,
        };
    }
    const QString ownerKeyStr = (enrichOwner && enrichOwner->valid()) ? enrichOwner->cacheKey() : routed.path;
    const QString key = ownerKeyStr + QLatin1Char('|') + display.title
        + QLatin1Char('|') + display.artistName + QLatin1Char('|') + routed.date + QLatin1Char('|')
        + QString::number(display.durationMs) + QLatin1Char('|') + routed.isrc;
    if (m_enrichedExtensionObservationKeys.contains(key)) return;
    if (m_enrichedExtensionObservationKeys.size() >= 2000) {
        m_enrichedExtensionObservationKeys.clear();
    }
    m_enrichedExtensionObservationKeys.insert(key);
    (void)m_catalogueOwner->submit(this, CoreCommand{
        QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
        std::move(*prepared), {}}, {});
}

void AppCore::loadExtensionMetadataCache()
{
    const QString cacheDir = !m_stores.profile().cache.isEmpty()
        ? m_stores.profile().cache
        : QFileInfo(m_stores.artwork()).absolutePath();
    if (cacheDir.isEmpty()) return;
    QFile file(QDir(cacheDir).filePath(QStringLiteral("extension-metadata-v1.json")));
    if (!file.open(QIODevice::ReadOnly)) return;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    if (!doc.isObject()) return;
    const QJsonObject root = doc.object();
    const int version = root.value(QStringLiteral("version")).toInt();
    if (version != 2 && version != 3) return;
    const QJsonObject tracksObj = root.value(QStringLiteral("tracks")).toObject();
    for (auto it = tracksObj.cbegin(); it != tracksObj.cend(); ++it) {
        const QJsonObject o = it.value().toObject();
        CachedExtensionTrackMeta m;
        m.title = o.value(QStringLiteral("title")).toString();
        m.artist = o.value(QStringLiteral("artist")).toString();
        m.album = o.value(QStringLiteral("album")).toString();
        m.date = o.value(QStringLiteral("date")).toString();
        m.durationMs = o.value(QStringLiteral("durationMs")).toInteger();
        m.trackNumber = o.value(QStringLiteral("trackNumber")).toInt();
        m.discNumber = o.value(QStringLiteral("discNumber")).toInt();
        m.albumKey = o.value(QStringLiteral("albumKey")).toString();
        m.artistKey = o.value(QStringLiteral("artistKey")).toString();
        // Version 2 artwork hints lack subject-scoped digest provenance.
        if (version == 3) {
            m.artworkRef = o.value(QStringLiteral("artworkRef")).toString();
            m.artworkSha256 = o.value(QStringLiteral("artworkSha256")).toString();
            m.artworkWidth = o.value(QStringLiteral("artworkWidth")).toInt();
            m.artworkHeight = o.value(QStringLiteral("artworkHeight")).toInt();
            m.artworkProvisional = o.value(QStringLiteral("artworkProvisional")).toBool(false);
        }
        m.listingId = o.value(QStringLiteral("listingId")).toString();
        m.recordingId = o.value(QStringLiteral("recordingId")).toString();
        m.releaseId = o.value(QStringLiteral("releaseId")).toString();
        m.updatedMs = o.value(QStringLiteral("updatedMs")).toInteger();
        m_extensionTrackMetaCache.insert(it.key(), std::move(m));
    }
    const QJsonObject albumsObj = root.value(QStringLiteral("albums")).toObject();
    for (auto it = albumsObj.cbegin(); it != albumsObj.cend(); ++it) {
        const QJsonObject o = it.value().toObject();
        CachedExtensionAlbumMeta m;
        m.title = o.value(QStringLiteral("title")).toString();
        m.date = o.value(QStringLiteral("date")).toString();
        // Version 2 artwork hints lack subject-scoped digest provenance.
        if (version == 3) {
            m.artworkRef = o.value(QStringLiteral("artworkRef")).toString();
            m.artworkSha256 = o.value(QStringLiteral("artworkSha256")).toString();
            m.artworkWidth = o.value(QStringLiteral("artworkWidth")).toInt();
            m.artworkHeight = o.value(QStringLiteral("artworkHeight")).toInt();
            m.artworkProvisional = o.value(QStringLiteral("artworkProvisional")).toBool(false);
        }
        m.listingId = o.value(QStringLiteral("listingId")).toString();
        m.recordingId = o.value(QStringLiteral("recordingId")).toString();
        m.releaseId = o.value(QStringLiteral("releaseId")).toString();
        m.updatedMs = o.value(QStringLiteral("updatedMs")).toInteger();
        m_extensionAlbumMetaCache.insert(it.key(), std::move(m));
    }
    m_extensionMetaLastSavedMs = QDateTime::currentMSecsSinceEpoch();
}

void AppCore::saveExtensionMetadataCache(bool force)
{
    if (!m_extensionMetaCacheDirty) return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!force && (now - m_extensionMetaLastSavedMs) < 3000) return;
    const QString cacheDir = !m_stores.profile().cache.isEmpty()
        ? m_stores.profile().cache
        : QFileInfo(m_stores.artwork()).absolutePath();
    if (cacheDir.isEmpty()) return;
    QDir().mkpath(cacheDir);
    m_extensionMetaCacheDirty = false;
    m_extensionMetaLastSavedMs = now;

    QJsonObject tracksObj;
    for (auto it = m_extensionTrackMetaCache.cbegin(); it != m_extensionTrackMetaCache.cend(); ++it) {
        const auto &m = it.value();
        QJsonObject o;
        if (!m.title.isEmpty()) o.insert(QStringLiteral("title"), m.title);
        if (!m.artist.isEmpty()) o.insert(QStringLiteral("artist"), m.artist);
        if (!m.album.isEmpty()) o.insert(QStringLiteral("album"), m.album);
        if (!m.date.isEmpty()) o.insert(QStringLiteral("date"), m.date);
        if (m.durationMs > 0) o.insert(QStringLiteral("durationMs"), m.durationMs);
        if (m.trackNumber > 0) o.insert(QStringLiteral("trackNumber"), m.trackNumber);
        if (m.discNumber > 0) o.insert(QStringLiteral("discNumber"), m.discNumber);
        if (!m.albumKey.isEmpty()) o.insert(QStringLiteral("albumKey"), m.albumKey);
        if (!m.artistKey.isEmpty()) o.insert(QStringLiteral("artistKey"), m.artistKey);
        if (!m.artworkRefDead) {
            if (!m.artworkRef.isEmpty()) o.insert(QStringLiteral("artworkRef"), m.artworkRef);
            if (!m.artworkSha256.isEmpty()) o.insert(QStringLiteral("artworkSha256"), m.artworkSha256);
            if (m.artworkWidth > 0) o.insert(QStringLiteral("artworkWidth"), m.artworkWidth);
            if (m.artworkHeight > 0) o.insert(QStringLiteral("artworkHeight"), m.artworkHeight);
            if (m.artworkProvisional) o.insert(QStringLiteral("artworkProvisional"), true);
        }
        if (!m.listingId.isEmpty()) o.insert(QStringLiteral("listingId"), m.listingId);
        if (!m.recordingId.isEmpty()) o.insert(QStringLiteral("recordingId"), m.recordingId);
        if (!m.releaseId.isEmpty()) o.insert(QStringLiteral("releaseId"), m.releaseId);
        if (m.updatedMs > 0) o.insert(QStringLiteral("updatedMs"), m.updatedMs);
        tracksObj.insert(it.key(), o);
    }
    QJsonObject albumsObj;
    for (auto it = m_extensionAlbumMetaCache.cbegin(); it != m_extensionAlbumMetaCache.cend(); ++it) {
        const auto &m = it.value();
        QJsonObject o;
        if (!m.title.isEmpty()) o.insert(QStringLiteral("title"), m.title);
        if (!m.date.isEmpty()) o.insert(QStringLiteral("date"), m.date);
        if (!m.artworkRefDead) {
            if (!m.artworkRef.isEmpty()) o.insert(QStringLiteral("artworkRef"), m.artworkRef);
            if (!m.artworkSha256.isEmpty()) o.insert(QStringLiteral("artworkSha256"), m.artworkSha256);
            if (m.artworkWidth > 0) o.insert(QStringLiteral("artworkWidth"), m.artworkWidth);
            if (m.artworkHeight > 0) o.insert(QStringLiteral("artworkHeight"), m.artworkHeight);
            if (m.artworkProvisional) o.insert(QStringLiteral("artworkProvisional"), true);
        }
        if (!m.listingId.isEmpty()) o.insert(QStringLiteral("listingId"), m.listingId);
        if (!m.recordingId.isEmpty()) o.insert(QStringLiteral("recordingId"), m.recordingId);
        if (!m.releaseId.isEmpty()) o.insert(QStringLiteral("releaseId"), m.releaseId);
        if (m.updatedMs > 0) o.insert(QStringLiteral("updatedMs"), m.updatedMs);
        albumsObj.insert(it.key(), o);
    }
    QJsonObject root;
    root.insert(QStringLiteral("version"), 3);
    root.insert(QStringLiteral("tracks"), tracksObj);
    root.insert(QStringLiteral("albums"), albumsObj);

    const QString target = QDir(cacheDir).filePath(QStringLiteral("extension-metadata-v1.json"));
    const QString tmp = target + QStringLiteral(".tmp");
    QFile file(tmp);
    if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
        file.close();
        QFile::remove(target);
        QFile::rename(tmp, target);
    }
}


std::optional<AppCore::CachedArtworkHint> AppCore::lookupCachedExtensionArtwork(
    const QString &mediaUri, const QString &connectionId, bool *blockedByPinOut) const
{
    if (blockedByPinOut) *blockedByPinOut = false;
    const auto ref = MediaRef::fromUri(mediaUri);
    if (!ref) return std::nullopt;
    const QString extId = ref->extensionId;
    const QString uri = ref->toUri();
    const auto routing = serviceRouting();
    const auto lookup = [&](const QString &pin) -> std::optional<CachedArtworkHint> {
        const auto keys = artworkOwners(uri, extId, pin, routing.get());
        std::optional<CachedArtworkHint> best;
        qint64 newest = -1;
        for (const auto &owner : keys) {
            const auto it = m_extensionTrackMetaCache.constFind(owner.cacheKey());
            if (it == m_extensionTrackMetaCache.cend()) continue;
            const auto consider = [&](const auto &art) {
                if (art.artworkRefDead || art.artworkRef.isEmpty()) return;
                if (best && (best->provisional == art.artworkProvisional
                              ? art.updatedMs <= newest : art.artworkProvisional)) return;
                best = CachedArtworkHint{art.artworkRef, art.artworkSha256, extId, owner.account,
                    it->listingId, it->recordingId, it->releaseId, owner.isPublic(),
                    art.artworkProvisional, art.artworkWidth, art.artworkHeight, it->albumKey};
                newest = art.updatedMs;
            };
            if (!it->artworkRef.isEmpty()) {
                consider(*it);
            } else if (!it->albumKey.isEmpty()) {
                const auto album = m_extensionAlbumMetaCache.constFind(extensionAlbumCacheKey(owner, it->albumKey));
                if (album != m_extensionAlbumMetaCache.cend()) consider(*album);
            }
        }
        return best;
    };
    if (!connectionId.isEmpty()) {
        if (auto hint = lookup(connectionId)) return hint;
    }
    if (auto hint = lookup({})) return hint;

    if (blockedByPinOut != nullptr) {
        const QString acctPrefix = QStringLiteral("ext-owner|1|") + extId + QLatin1Char('|');
        const QString uriSuffix = QLatin1Char('|') + uri;
        for (auto it = m_extensionTrackMetaCache.cbegin(); it != m_extensionTrackMetaCache.cend(); ++it) {
            if (!it.key().startsWith(acctPrefix) || !it.key().endsWith(uriSuffix)) continue;
            if (!it.value().artworkRefDead && !it.value().artworkRef.isEmpty()) {
                *blockedByPinOut = true;
                break;
            }
        }
    }
    return std::nullopt;
}

std::optional<AppCore::CachedCoreIds> AppCore::lookupCachedExtensionCoreIds(
    const QString &mediaUri, const QString &connectionId) const
{
    if (mediaUri.isEmpty()) return std::nullopt;
    const auto ref = MediaRef::fromUri(mediaUri);
    if (!ref || ref->extensionId.isEmpty() || ref->item.isEmpty()) return std::nullopt;

    const QString extId = ref->extensionId;
    const QString uri = ref->toUri();
    const QString trimmedConn = connectionId.trimmed();
    QString normalizedConn = trimmedConn;
    if (!trimmedConn.isEmpty()) {
        if (const auto routing = serviceRouting()) {
            if (const auto active = routing->connectionForAccountPin(extId, trimmedConn);
                active && !active->isEmpty()) {
                normalizedConn = *active;
            }
        }
    }

    CachedCoreIds out;
    const auto mergeFrom = [&](const CachedExtensionTrackMeta &m) {
        if (out.listingId.isEmpty() && !m.listingId.isEmpty()) out.listingId = m.listingId;
        if (out.recordingId.isEmpty() && !m.recordingId.isEmpty()) out.recordingId = m.recordingId;
        if (out.releaseId.isEmpty() && !m.releaseId.isEmpty()) out.releaseId = m.releaseId;
    };

    if (!trimmedConn.isEmpty()) {
        const QStringList candidates = (normalizedConn != trimmedConn)
            ? QStringList{normalizedConn, trimmedConn}
            : QStringList{normalizedConn};
        for (const QString &acct : candidates) {
            const QString acctKey = QStringLiteral("ext-owner|1|") + extId + QLatin1Char('|')
                + acct + QLatin1Char('|') + uri;
            if (const auto it = m_extensionTrackMetaCache.constFind(acctKey);
                it != m_extensionTrackMetaCache.cend()) {
                mergeFrom(it.value());
            }
        }
    }

    const QString pubKey = QStringLiteral("ext-owner|0|") + extId + QStringLiteral("||") + uri;
    if (const auto it = m_extensionTrackMetaCache.constFind(pubKey);
        it != m_extensionTrackMetaCache.cend()) {
        mergeFrom(it.value());
    }

    if (out.empty()) return std::nullopt;
    return out;
}

void AppCore::rememberExtensionTrackMetadata(const Track &rawTrack, bool fresherLive)
{
    if (!rawTrack.hasServiceSource()) return;
    QVector<Track> batch;
    batch.push_back(rawTrack);
    rememberExtensionTrackMetadata(batch, nullptr, /*patchLiveQueue=*/false, fresherLive);
}

void AppCore::rememberExtensionTrackMetadata(const QVector<Track> &tracks,
                                             muzaiten::domain::CoreStore *openedCore,
                                             bool patchLiveQueue,
                                             bool fresherLive)
{
    if (tracks.isEmpty()) return;
    const auto routing = serviceRouting();
    const auto publicLookup = m_extensions ? m_extensions->publicMetadataCacheLookup() : PublicMetadataCacheLookup{};
    const qint64 now = QDateTime::currentMSecsSinceEpoch();

    std::optional<muzaiten::domain::CoreStore> localCore;
    muzaiten::domain::CoreStore *corePtr = openedCore;
    bool coreOpenAttempted = (corePtr != nullptr);
    const auto ensureCore = [&]() -> muzaiten::domain::CoreStore * {
        if (!coreOpenAttempted) {
            coreOpenAttempted = true;
            if (m_selectedHistory) {
                if (auto opened = muzaiten::domain::CoreStore::open(m_selectedHistory->corePath())) {
                    localCore.emplace(std::move(*opened));
                    corePtr = &*localCore;
                }
            }
        }
        return corePtr;
    };

    bool anyTrackChanged = false;
    bool anyAlbumChanged = false;
    for (const Track &rawTrack : tracks) {
        if (!rawTrack.hasServiceSource()) continue;
        const auto ownerKey = extensionTrackOwnerKey(rawTrack, routing.get());
        if (!ownerKey || !ownerKey->valid()) continue;
        // The public metadata cache is a Shared destination: title and duration come only
        // from held public catalogue metadata via the Shared helper, never from row fields.
        Track::PersistedDisplayFields display;
        if (ownerKey->isPublic()) {
            display = sharedExtensionDisplayFields(rawTrack, ensureCore(), routing.get(), publicLookup);
        } else {
            display = rawTrack.persistedDisplayFields(Track::Destination::Private);
        }
        const Track &track = rawTrack;
        const QString cacheKey = ownerKey->cacheKey();
        auto &entry = m_extensionTrackMetaCache[cacheKey];
        bool changed = false;
        const auto takeStr = [&](QString &dst, const QString &src) {
            if (!src.isEmpty() && dst != src && (dst.isEmpty() || src.size() > dst.size())) {
                dst = src;
                changed = true;
            }
        };
        if (entry.title.isEmpty() && !display.title.isEmpty()) { entry.title = display.title; changed = true; }
        if (entry.artist.isEmpty() && !display.artistName.isEmpty()) { entry.artist = display.artistName; changed = true; }
        if (entry.album.isEmpty() && !display.albumTitle.isEmpty()) { entry.album = display.albumTitle; changed = true; }
        takeStr(entry.date, track.date.trimmed());
        if (entry.durationMs <= 0 && display.durationMs > 0) { entry.durationMs = display.durationMs; changed = true; }
        if (entry.trackNumber <= 0 && track.trackNumber > 0) { entry.trackNumber = track.trackNumber; changed = true; }
        if (entry.discNumber <= 0 && track.discNumber > 0) { entry.discNumber = track.discNumber; changed = true; }
        if (entry.albumKey.isEmpty() && !track.extensionAlbumKey.isEmpty()) { entry.albumKey = track.extensionAlbumKey; changed = true; }
        if (entry.artistKey.isEmpty() && !track.extensionArtistKey.isEmpty()) { entry.artistKey = track.extensionArtistKey; changed = true; }
        if (entry.listingId.isEmpty() && !track.extensionListingId.isEmpty()) { entry.listingId = track.extensionListingId; changed = true; }
        if (track.localCatalogue) {
            const QString recId = !track.localCatalogue->canonicalRecording.isEmpty()
                ? track.localCatalogue->canonicalRecording
                : track.localCatalogue->recording;
            if (entry.recordingId.isEmpty() && !recId.isEmpty()) { entry.recordingId = recId; changed = true; }
            if (entry.releaseId.isEmpty() && !track.localCatalogue->release.isEmpty()) {
                entry.releaseId = track.localCatalogue->release;
                changed = true;
            }
        }
        const bool artworkOwnerKnown = ownerKey->isPublic() || !track.extensionConnectionId.isEmpty()
            || (track.extensionListing && track.extensionListing->accountScoped)
            || ownerKey->account == ExtensionCatalogue::extensionOwnerAccountToken;
        if (artworkOwnerKnown && track.path == ownerKey->uri && !track.extensionArtworkPublicFallback
            && (entry.albumKey.isEmpty() || track.extensionAlbumKey.isEmpty() || entry.albumKey == track.extensionAlbumKey)
            && applyExtensionArtworkReplacement(
                entry.artworkRef, entry.artworkSha256, entry.artworkWidth, entry.artworkHeight,
                entry.artworkProvisional, entry.artworkRefDead,
                track.extensionArtworkRef, track.extensionArtworkSha256,
                track.extensionArtworkWidth, track.extensionArtworkHeight,
                track.extensionArtworkProvisional, track.extensionArtworkRefDead, fresherLive)) {
            changed = true;
        }
        if (ownerKey->isPublic() && m_extensions && (!entry.title.isEmpty() || entry.durationMs > 0)) {
            m_extensions->notePublicTrackMetadata(cacheKey, entry.title, entry.durationMs);
        }
        if (changed) {
            entry.updatedMs = now;
            if (m_runtimeIpcV2 && (!entry.listingId.isEmpty() || !entry.recordingId.isEmpty() || !entry.releaseId.isEmpty()))
                m_runtimeIpcV2->notifyExtensionArtworkBound(ownerKey->uri, ownerKey->account);
            anyTrackChanged = true;
        }
        if (!track.extensionAlbumKey.isEmpty()) {
            const QString albCacheKey = extensionAlbumCacheKey(*ownerKey, track.extensionAlbumKey);
            auto &alb = m_extensionAlbumMetaCache[albCacheKey];
            bool albChanged = false;
            if (alb.title.isEmpty() && !display.albumTitle.isEmpty()) { alb.title = display.albumTitle; albChanged = true; }
            if (!track.date.trimmed().isEmpty()
                && (alb.date.isEmpty() || track.date.trimmed().size() > alb.date.size())) {
                alb.date = track.date.trimmed();
                albChanged = true;
            }
            // A track's artwork does not establish an album cover.
            if (albChanged) {
                alb.updatedMs = now;
                anyAlbumChanged = true;
            }
        }
    }

    if (anyTrackChanged) {
        m_extensionMetaCacheDirty = true;
        if (m_extensionTrackMetaCache.size() > 12000) {
            QVector<QPair<qint64, QString>> ages;
            ages.reserve(m_extensionTrackMetaCache.size());
            for (auto it = m_extensionTrackMetaCache.cbegin(); it != m_extensionTrackMetaCache.cend(); ++it) {
                ages.append({it.value().updatedMs, it.key()});
            }
            std::sort(ages.begin(), ages.end());
            const int drop = static_cast<int>(m_extensionTrackMetaCache.size()) - 9000;
            for (int i = 0; i < drop && i < ages.size(); ++i) {
                m_extensionTrackMetaCache.remove(ages.at(i).second);
            }
        }
    }
    if (anyAlbumChanged) {
        m_extensionMetaCacheDirty = true;
        if (m_extensionAlbumMetaCache.size() > 4000) {
            QVector<QPair<qint64, QString>> ages;
            ages.reserve(m_extensionAlbumMetaCache.size());
            for (auto it = m_extensionAlbumMetaCache.cbegin(); it != m_extensionAlbumMetaCache.cend(); ++it) {
                ages.append({it.value().updatedMs, it.key()});
            }
            std::sort(ages.begin(), ages.end());
            const int drop = static_cast<int>(m_extensionAlbumMetaCache.size()) - 3000;
            for (int i = 0; i < drop && i < ages.size(); ++i) {
                m_extensionAlbumMetaCache.remove(ages.at(i).second);
            }
        }
    }
    if (anyTrackChanged || anyAlbumChanged) {
        saveExtensionMetadataCache(false);
    }
    if (patchLiveQueue && m_player) {
        if (m_player->mergeExtensionTrackMetadata(tracks, fresherLive) && m_queueSession) {
            m_queueSession->scheduleQueueStateSave();
        }
    }
}

void AppCore::rememberExtensionArtworkSha256(const QString &subjectUri, const QString &extensionId,
                                             const QString &connectionId, const QString &artworkRef,
                                             const QString &sha256Hex)
{
    if (artworkRef.isEmpty() || sha256Hex.size() != 64
        || QString::fromLatin1(QByteArray::fromHex(sha256Hex.toLatin1()).toHex()) != sha256Hex) return;
    updateExtensionArtwork(subjectUri, extensionId, connectionId,
                           {ExtensionArtworkUpdate::Kind::Digest, artworkRef, {}, sha256Hex});
}

void AppCore::markExtensionTrackArtworkRefDead(const QString &subjectUri, const QString &extensionId,
                                               const QString &connectionId, const QString &deadRef)
{
    if (deadRef.isEmpty()) return;
    updateExtensionArtwork(subjectUri, extensionId, connectionId,
                           {ExtensionArtworkUpdate::Kind::Dead, deadRef, {}, {}});
}

void AppCore::healExtensionTrackArtworkRef(const QString &subjectUri, const QString &extensionId,
                                           const QString &connectionId, const QString &newRef,
                                           const QString &newSha256Hex, bool newProvisional,
                                           const QString &requestedRef, bool publicScope)
{
    if (newRef.isEmpty() || (!publicScope && connectionId.isEmpty())) return;
    updateExtensionArtwork(subjectUri, extensionId, publicScope ? QString{} : connectionId,
                           {ExtensionArtworkUpdate::Kind::Heal, requestedRef, newRef, newSha256Hex, newProvisional});
}

void AppCore::updateExtensionArtwork(const QString &subjectUri, const QString &extensionId,
                                     const QString &connectionId, ExtensionArtworkUpdate update)
{
    const auto routing = serviceRouting();
    const auto keys = artworkOwners(subjectUri, extensionId, connectionId, routing.get());
    if (keys.isEmpty()) return;
    const auto &owner = keys.first();
    if (!owner.isPublic() && routing) {
        const auto ext = routing->extension(extensionId);
        if (ext && ext->hasAccountConnections() && !routing->connectionForAccountPin(extensionId, connectionId)) return;
    }

    const auto current = lookupCachedExtensionArtwork(subjectUri, connectionId);
    if (current && current->isPublic == owner.isPublic()) {
        if (current->artworkRef != update.requestedRef
            && (!update.requestedRef.isEmpty() || current->artworkRef != update.resolvedRef)) return;
        if (update.provisional && !current->provisional) return;
        if (update.kind == ExtensionArtworkUpdate::Kind::Digest && !current->artworkSha256.isEmpty()
            && current->artworkSha256 != update.sha256) return;
        update.albumKey = current->albumKey;
    }
    bool changed = false;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (const auto &key : keys) {
        auto it = m_extensionTrackMetaCache.find(key.cacheKey());
        if (it == m_extensionTrackMetaCache.end()) {
            if (key != owner || update.kind != ExtensionArtworkUpdate::Kind::Heal) continue;
            CachedExtensionTrackMeta entry;
            entry.albumKey = update.albumKey;
            it = m_extensionTrackMetaCache.insert(key.cacheKey(), std::move(entry));
        }
        if (!update.albumKey.isEmpty() && !it->albumKey.isEmpty() && update.albumKey != it->albumKey) continue;
        if (update.apply(it->artworkRef, it->artworkSha256, it->artworkWidth, it->artworkHeight,
                         it->artworkProvisional, it->artworkRefDead)) {
            it->updatedMs = now;
            changed = true;
        }
    }
    if (changed) {
        m_extensionMetaCacheDirty = true;
        saveExtensionMetadataCache(false);
    }
    if (m_player && m_player->updateExtensionArtwork(owner, update) && m_queueSession)
        m_queueSession->scheduleQueueStateSave();
}

void AppCore::clearExtensionArtworkCacheHints()
{
    bool changed = false;
    for (auto it = m_extensionTrackMetaCache.begin(); it != m_extensionTrackMetaCache.end(); ++it) {
        if (it->artworkRefDead) {
            it->artworkRefDead = false;
            changed = true;
        }
        if (!it->artworkSha256.isEmpty()) {
            it->artworkSha256.clear();
            changed = true;
        }
    }
    for (auto it = m_extensionAlbumMetaCache.begin(); it != m_extensionAlbumMetaCache.end(); ++it) {
        if (it->artworkRefDead) {
            it->artworkRefDead = false;
            changed = true;
        }
        if (!it->artworkSha256.isEmpty()) {
            it->artworkSha256.clear();
            changed = true;
        }
    }
    if (changed) {
        m_extensionMetaCacheDirty = true;
        saveExtensionMetadataCache(false);
    }
}

void AppCore::hydrateExtensionTracks(QVector<Track> &tracks, bool fresherLive, bool patchLiveQueue,
                                     std::shared_ptr<const ServiceRoutingTable> routingOverride)
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;
    if (tracks.isEmpty()) return;
    const bool hasAnyExtension = std::ranges::any_of(tracks, [](const Track &track) {
        return track.hasServiceSource() || !track.extensionListingId.isEmpty();
    });
    if (!hasAnyExtension) return;

    const auto routing = routingOverride ? std::move(routingOverride) : serviceRouting();
    std::optional<CoreStore> core;
    if (m_selectedHistory) {
        if (auto opened = CoreStore::open(m_selectedHistory->corePath())) core.emplace(std::move(*opened));
    }

    for (Track &track : tracks) {
        if (!track.hasServiceSource() && track.extensionListingId.isEmpty()) continue;
        if (core) QueueSession::hydrateListingIdentity(*core, *routing, track);
    }
    rememberExtensionTrackMetadata(tracks, core ? &*core : nullptr, /*patchLiveQueue=*/false, fresherLive);

    for (Track &track : tracks) {
        if (!track.hasServiceSource() && track.extensionListingId.isEmpty()) continue;
        const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
        const auto ownerKey = extensionTrackOwnerKey(track, routing.get(), &route);
        if (!ownerKey || !ownerKey->valid()) continue;
        if (const auto it = m_extensionTrackMetaCache.constFind(ownerKey->cacheKey()); it != m_extensionTrackMetaCache.cend()) {
            const auto &m = it.value();
            if ((track.title.isEmpty() || (track.extensionAccountDisplayMask & Track::AccountDisplayTitle))
                && !m.title.isEmpty()) {
                track.title = m.title;
                track.clearAccountDisplayField(Track::AccountDisplayTitle);
            }
            if (track.artistName.isEmpty() && !m.artist.isEmpty()) track.artistName = m.artist;
            if (track.albumTitle.isEmpty() && !m.album.isEmpty()) track.albumTitle = m.album;
            if (!m.date.isEmpty() && (track.date.isEmpty() || m.date.size() > track.date.size())) track.date = m.date;
            if ((track.durationMs <= 0 || (track.extensionAccountDisplayMask & Track::AccountDisplayDuration))
                && m.durationMs > 0) {
                track.durationMs = m.durationMs;
                track.clearAccountDisplayField(Track::AccountDisplayDuration);
            }
            if (track.trackNumber <= 0 && m.trackNumber > 0) track.trackNumber = m.trackNumber;
            if (track.discNumber <= 0 && m.discNumber > 0) track.discNumber = m.discNumber;
            if (track.extensionAlbumKey.isEmpty() && !m.albumKey.isEmpty()) track.extensionAlbumKey = m.albumKey;
            if (track.extensionArtistKey.isEmpty() && !m.artistKey.isEmpty()) track.extensionArtistKey = m.artistKey;
            if (track.extensionListingId.isEmpty() && !m.listingId.isEmpty()) track.extensionListingId = m.listingId;
        }
        if (!track.extensionAlbumKey.isEmpty()) {
            const QString albKey = extensionAlbumCacheKey(*ownerKey, track.extensionAlbumKey);
            if (const auto ait = m_extensionAlbumMetaCache.constFind(albKey); ait != m_extensionAlbumMetaCache.cend()) {
                const auto &a = ait.value();
                if (!a.date.isEmpty() && (track.date.isEmpty() || a.date.size() > track.date.size())) track.date = a.date;
            }
        }
        if (track.path != ownerKey->uri) continue;
        const auto hint = lookupCachedExtensionArtwork(track.path,
            !track.extensionListing && track.extensionConnectionId.isEmpty() ? QString{} : ownerKey->account);
        if (hint && (track.extensionAlbumKey.isEmpty() || hint->albumKey.isEmpty()
                     || track.extensionAlbumKey == hint->albumKey)) {
            mergeExtensionArtwork(track, hint->artworkRef, hint->artworkSha256, hint->width, hint->height,
                                  hint->provisional, false, hint->isPublic && !ownerKey->isPublic(), !fresherLive);
            if (track.extensionListingId.isEmpty() && !hint->listingId.isEmpty()) {
                track.extensionListingId = hint->listingId;
            }
        }
    }
    const auto patchLiveQueueOnce = qScopeGuard([this, &tracks, fresherLive, patchLiveQueue]() {
        if (patchLiveQueue && m_player && !tracks.isEmpty()) {
            if (m_player->mergeExtensionTrackMetadata(tracks, fresherLive) && m_queueSession) {
                m_queueSession->scheduleQueueStateSave();
            }
        }
    });
    if (!core) return;
    const auto install = core->installation();
    if (!install || install->listener.empty()) return;
    const auto sourceIndex = m_catalogueOwner ? m_catalogueOwner->sourceIndex() : nullptr;

    std::vector<std::string> subjects;
    QHash<QString, QVector<qsizetype>> subjectRows;
    for (qsizetype i = 0; i < tracks.size(); ++i) {
        Track &track = tracks[i];
        if (!track.hasServiceSource() && track.extensionListingId.isEmpty()) continue;
        std::optional<MediaRef> ref;
        if (const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
            route.status == ServiceRouteResult::Status::Routed) {
            ref = MediaRef::fromUri(route.uri);
        }
        if (!ref) ref = MediaRef::fromUri(track.path);
        std::string canonical;
        if (track.localCatalogue && !track.localCatalogue->canonicalRecording.isEmpty()) {
            canonical = track.localCatalogue->canonicalRecording.toStdString();
        } else if (track.localCatalogue && !track.localCatalogue->recording.isEmpty()) {
            const std::string raw = track.localCatalogue->recording.toStdString();
            if (const auto grp = core->canonical(AliasRelation::SameAs, raw); grp && !grp->canonical.empty()) {
                canonical = grp->canonical;
            } else {
                canonical = raw;
            }
            track.localCatalogue->canonicalRecording = QString::fromStdString(canonical);
        } else if (ref || !track.extensionListingId.isEmpty()) {
            const auto match = resolveExtensionObservation(*core, *routing, track);
            if (match.found()) {
                auto &id = track.localCatalogue.emplace();
                id.recording = QString::fromStdString(match.recordingId);
                id.observedRecording = id.recording;
                if (const auto grp = core->canonical(AliasRelation::SameAs, match.recordingId); grp && !grp->canonical.empty()) {
                    canonical = grp->canonical;
                } else {
                    canonical = match.recordingId;
                }
                id.canonicalRecording = QString::fromStdString(canonical);
                if (track.extensionListingId.isEmpty() && !match.listingId.empty()) {
                    track.extensionListingId = QString::fromStdString(match.listingId);
                }
            }
        }
        QueueSession::hydrateListingIdentity(*core, *routing, track);
        if (!track.extensionListing && track.extensionConnectionId.isEmpty() && sourceIndex && !canonical.empty() && ref) {
            const QStringList services = routing->declaredServices(ref->extensionId);
            if (const auto group = sourceIndex->find(canonical)) {
                for (const auto &src : group->sources) {
                    const auto *addr = std::get_if<ListingSourceAddress>(&src.address);
                    if (!addr || addr->accountScoped) continue;
                    const QString svc = QString::fromStdString(addr->service);
                    const QString key = QString::fromStdString(addr->key);
                    if (key == ref->item && services.contains(svc)) {
                        track.extensionListing = TrackListingIdentity{
                            .service = svc,
                            .key = key,
                            .ownerExtension = {},
                            .ownerAccount = {},
                            .instance = {},
                            .accountScoped = false,
                        };
                        if (track.extensionListingId.isEmpty())
                            track.extensionListingId = QString::fromStdString(src.accepted.id);
                        track.extensionConnectionId.clear();
                        break;
                    }
                }
            }
        }
        if (canonical.empty()) continue;
        const QString key = QString::fromStdString(canonical);
        auto &rows = subjectRows[key];
        if (rows.isEmpty()) subjects.push_back(canonical);
        rows.push_back(i);
    }
    if (subjects.empty()) return;

    const auto ratings = core->activeRatings(install->listener, subjects);
    if (ratings && ratings->size() == subjects.size()) {
        for (std::size_t s = 0; s < subjects.size(); ++s) {
            const auto &rating = ratings->at(s);
            const QVector<qsizetype> rows = subjectRows.value(QString::fromStdString(subjects[s]));
            for (const qsizetype row : rows) {
                if (rating.state == PersonalState::Unobserved) {
                    tracks[row].hasUserRating = false;
                } else {
                    LocalCatalogue::applyActiveRating(tracks[row], rating);
                }
            }
        }
    }
    const auto prefs = core->activePreferences(install->listener, subjects);
    if (prefs && prefs->size() == subjects.size()) {
        for (std::size_t s = 0; s < subjects.size(); ++s) {
            const auto &pref = prefs->at(s);
            const QVector<qsizetype> rows = subjectRows.value(QString::fromStdString(subjects[s]));
            for (const qsizetype row : rows) {
                LocalCatalogue::applyActivePreference(tracks[row], pref);
            }
        }
    }
}

void AppCore::rehydrateLiveQueueExtensionTracks(std::shared_ptr<const ServiceRoutingTable> routingOverride)
{
    if (m_shutdownStarted || !m_player) return;
    QVector<Track> extTracks;
    QSet<QString> seenOccurrences;
    const auto &queue = m_player->queue();
    extTracks.reserve(queue.size());
    for (const Track &track : queue) {
        if (!track.hasServiceSource() && track.extensionListingId.isEmpty()) continue;
        extTracks.push_back(track);
        if (!track.queueOccurrenceId.isEmpty()) seenOccurrences.insert(track.queueOccurrenceId);
    }
    const Track &current = m_player->currentTrack();
    if ((current.hasServiceSource() || !current.extensionListingId.isEmpty())
        && !current.queueOccurrenceId.isEmpty()
        && !seenOccurrences.contains(current.queueOccurrenceId)) {
        extTracks.push_back(current);
    }
    if (extTracks.isEmpty()) return;
    hydrateExtensionTracks(extTracks, /*fresherLive=*/false, /*patchLiveQueue=*/false, std::move(routingOverride));
    if (m_player->patchHydratedExtensionQueueRows(extTracks) && m_queueSession) {
        m_queueSession->scheduleQueueStateSave();
    }
}

void AppCore::scheduleExtensionQueueBackfill(int delayMs)
{
    if (m_shutdownStarted || !m_extensions || !m_player || m_extensionBackfillScheduled) return;
    m_extensionBackfillScheduled = true;
    QTimer::singleShot(std::max(0, delayMs), this, [this]() {
        m_extensionBackfillScheduled = false;
        pumpExtensionQueueBackfill();
    });
}

void AppCore::pumpExtensionQueueBackfill()
{
    using namespace ExtensionCatalogue;
    if (m_shutdownStarted || !m_extensions || !m_player || m_extensionBackfillInFlight) return;
    const quint64 rev = m_player->queueRevision();
    if (rev != m_extensionBackfillQueueRev) {
        m_extensionBackfillQueueRev = rev;
        m_extensionBackfillRequestsThisRev = 0;
    }
    if (m_extensionBackfillRequestsThisRev >= 30) return;

    const auto statuses = m_extensions->extensions();
    QHash<QString, ExtensionConnectionRef> readyConnections;
    for (const auto &ext : statuses) {
        if (ext.state != ExtensionStatus::State::Ready || !ext.granted.contains(ExtensionCatalogue::capability)) {
            continue;
        }
        for (const auto &conn : ext.connections) {
            if (conn.connected && !conn.retired) {
                readyConnections.insert(ext.id, conn.ref);
                break;
            }
        }
    }
    if (readyConnections.isEmpty()) return;

    const auto routing = m_extensions->serviceRouting();
    const auto &queue = m_player->queue();
    QStringList ytmBatchIds;
    QStringList ytmBatchAttemptKeys;
    qsizetype ytmBatchBytes = 6; // "batch:"
    std::optional<PendingBackfillJob> chosen;
    for (const Track &t : queue) {
        if (!t.hasServiceSource()) continue;
        const bool needsDate = t.date.trimmed().isEmpty();
        const bool needsArt = t.extensionArtworkRef.trimmed().isEmpty() || t.extensionArtworkRefDead;
        const bool needsArtist = t.artistName.trimmed().isEmpty();
        if (!needsDate && !needsArt && !needsArtist) continue;
        const auto route = routing->routeTrack(t, ServiceRoutingTable::TrackUse::ExtensionAction);
        if (route.status != ServiceRouteResult::Status::Routed) continue;
        const auto ref = MediaRef::fromUri(route.uri);
        if (!ref || ref->extensionId.isEmpty() || ref->item.isEmpty()) continue;
        const auto readyIt = readyConnections.constFind(ref->extensionId);
        if (readyIt == readyConnections.cend()) continue;
        const QString &activeConnId = readyIt.value().id;
        const bool publicListing = t.extensionListing && !t.extensionListing->accountScoped;
        if (!publicListing && route.connectionId != activeConnId) continue;
        const auto ownerKey = extensionTrackOwnerKey(t, routing.get(), &route);
        if (!ownerKey || !ownerKey->valid()) continue;

        if (ref->extensionId == QLatin1String("org.muzaiten.ytm")) {
            const QString attemptKey = QStringLiteral("rec|") + ownerKey->cacheKey();
            if (m_extensionBackfillAttempted.contains(attemptKey)
                || m_extensionBackfillInFlightKeys.contains(attemptKey)) {
                continue;
            }
            const qsizetype itemBytes = ref->item.toUtf8().size() + (ytmBatchIds.isEmpty() ? 0 : 1);
            if (!ytmBatchIds.contains(ref->item) && ytmBatchIds.size() < 38
                && ytmBatchBytes + itemBytes <= 480) {
                ytmBatchIds.append(ref->item);
                ytmBatchAttemptKeys.append(attemptKey);
                ytmBatchBytes += itemBytes;
            }
            continue;
        }

        const QString primary = routing ? routing->primaryService(ref->extensionId) : QString{};
        const QString service = primary.isEmpty() ? ref->extensionId : primary;
        if (!t.extensionAlbumKey.isEmpty()) {
            const QString attemptKey = QStringLiteral("alb|") + extensionAlbumCacheKey(*ownerKey, t.extensionAlbumKey);
            if (!m_extensionBackfillAttempted.contains(attemptKey)
                && !m_extensionBackfillInFlightKeys.contains(attemptKey)) {
                chosen = PendingBackfillJob{ref->extensionId, activeConnId, service, t.extensionAlbumKey, {}, route.uri, attemptKey};
                break;
            }
        }
        if (!chosen) {
            const QString attemptKey = QStringLiteral("rec|") + ownerKey->cacheKey();
            if (!m_extensionBackfillAttempted.contains(attemptKey)
                && !m_extensionBackfillInFlightKeys.contains(attemptKey)) {
                chosen = PendingBackfillJob{ref->extensionId, activeConnId, service, {}, ref->item, route.uri, attemptKey};
            }
        }
    }
    QStringList attemptKeys;
    if (!ytmBatchIds.isEmpty()) {
        attemptKeys = ytmBatchAttemptKeys;
        const QString ytmId = QStringLiteral("org.muzaiten.ytm");
        const QString ytmPrimary = routing ? routing->primaryService(ytmId) : QString{};
        chosen = PendingBackfillJob{
            ytmId,
            readyConnections.value(ytmId).id,
            ytmPrimary.isEmpty() ? QStringLiteral("ytm") : ytmPrimary,
            {},
            QStringLiteral("batch:") + ytmBatchIds.join(QLatin1Char(',')),
            {},
            {}
        };
    } else if (!chosen) {
        return;
    } else if (!chosen->attemptKey.isEmpty()) {
        attemptKeys.append(chosen->attemptKey);
    }

    const auto connIt = readyConnections.constFind(chosen->extensionId);
    if (connIt == readyConnections.cend()) return;

    m_extensionBackfillInFlight = true;
    for (const QString &key : attemptKeys) {
        m_extensionBackfillInFlightKeys.insert(key);
    }
    ++m_extensionBackfillRequestsThisRev;

    const bool isRelease = !chosen->albumKey.isEmpty();
    const bool isBatch = !isRelease && chosen->itemKey.startsWith(QLatin1String("batch:"));
    Reference queryRef;
    SubjectKind queryKind = SubjectKind::Recording;
    if (isRelease) {
        const auto relDecl = routing ? routing->serviceItem(chosen->extensionId, QStringLiteral("release")) : std::nullopt;
        queryRef = relDecl
            ? Reference{relDecl->service, relDecl->item, chosen->albumKey}
            : Reference{chosen->service, QStringLiteral("release"), chosen->albumKey};
        queryKind = SubjectKind::Release;
    } else {
        const auto playDecl = routing ? routing->playableServiceItem(chosen->extensionId) : std::nullopt;
        queryRef = playDecl
            ? Reference{playDecl->service, playDecl->item, chosen->itemKey}
            : Reference{chosen->service, QStringLiteral("recording"), chosen->itemKey};
        queryKind = (playDecl && playDecl->subjectKind == QLatin1String("track"))
            ? SubjectKind::Track
            : SubjectKind::Recording;
    }
    const QString extId = chosen->extensionId;
    const QString connId = connIt.value().id;
    const QPointer<AppCore> guard(this);

    m_extensions->requestCatalogue(m_extensionBackfillOwner, extId, connIt.value(),
        Detail{queryRef, queryKind, {}, isRelease ? 200 : (isBatch ? 50 : 1)},
        [guard, extId, connId, attemptKeys, queryRef, isRelease](Async::Result<ExtensionCatalogue::Result> reply) {
            if (!guard || guard->m_shutdownStarted) return;
            guard->m_extensionBackfillInFlight = false;
            for (const QString &key : attemptKeys) {
                guard->m_extensionBackfillInFlightKeys.remove(key);
            }
            const auto replyRouting = guard->serviceRouting();
            const bool succeeded = reply.ok() && reply.value
                && replyRouting->connectionForAccountPin(extId, connId) == connId;
            if (succeeded) {
                for (const QString &key : attemptKeys) {
                    guard->m_extensionBackfillAttempted.insert(key);
                    guard->m_extensionBackfillFailCounts.remove(key);
                }
                if (guard->m_extensionBackfillAttempted.size() > 8000) {
                    guard->m_extensionBackfillAttempted.clear();
                }
                const auto &res = *reply.value;
                const QStringList replyServices = replyRouting->declaredServices(extId);
                bool releasePublic = false;
                QString releaseDate;
                QString releaseTitle;
                QString releaseKey;
                std::optional<ExtensionCatalogue::Artwork> releaseArt;
                if (const auto *root = std::get_if<ExtensionCatalogue::Item>(&res.content)) {
                    if (isRelease && root->kind == SubjectKind::Release && root->source.ref == queryRef) {
                        releasePublic = isEffectivePublicCatalogueSource(*replyRouting, extId, root->source)
                            && isPublicCatalogueSubject(replyServices, *root);
                        releaseKey = root->source.ref.key;
                        if (const auto *t = std::get_if<QString>(&root->fields.title)) releaseTitle = *t;
                        if (const auto *r = std::get_if<QString>(&root->fields.released)) releaseDate = *r;
                        releaseArt = root->artwork;
                        if (releaseArt && !releaseKey.isEmpty()) {
                            const ExtensionTrackOwnerKey owner{{}, releasePublic ? ObservationScope::Public : ObservationScope::Account,
                                                               extId, releasePublic ? QString{} : connId};
                            auto &album = guard->m_extensionAlbumMetaCache[extensionAlbumCacheKey(owner, releaseKey)];
                            if (applyExtensionArtworkReplacement(
                                    album.artworkRef, album.artworkSha256, album.artworkWidth, album.artworkHeight,
                                    album.artworkProvisional, album.artworkRefDead, releaseArt->ref,
                                    releaseArt->sha256 ? QString::fromLatin1(releaseArt->sha256->toHex()) : QString{},
                                    releaseArt->width.value_or(0), releaseArt->height.value_or(0),
                                    releaseArt->provisional, false, true)) {
                                album.updatedMs = QDateTime::currentMSecsSinceEpoch();
                                guard->m_extensionMetaCacheDirty = true;
                            }
                        }
                    }
                }
                QHash<ExtensionTrackOwnerKey, Track> updatesByKey;
                const auto collectItem = [&](const ExtensionCatalogue::Item &item) {
                    auto projected = projectTrackFromItem(extId, connId, replyRouting.get(), item, false);
                    if (!projected) return;
                    Track t = std::move(*projected);
                    const bool itemPublic = t.extensionListing && !t.extensionListing->accountScoped;
                    const bool allowReleaseFallback = (!itemPublic || releasePublic) && !releaseKey.isEmpty()
                        && (t.extensionAlbumKey.isEmpty() || t.extensionAlbumKey == releaseKey);
                    if (allowReleaseFallback && t.albumTitle.isEmpty() && !releaseTitle.isEmpty()) t.albumTitle = releaseTitle;
                    if (allowReleaseFallback && t.extensionAlbumKey.isEmpty() && !releaseKey.isEmpty()) t.extensionAlbumKey = releaseKey;
                    if (allowReleaseFallback && t.date.isEmpty() && !releaseDate.isEmpty()) t.date = releaseDate;
                    if (allowReleaseFallback && releaseArt)
                        applyReleaseArtwork(t, releaseKey, releasePublic, *releaseArt);
                    guard->rememberExtensionTrackMetadata(t);
                    if (const auto itemOwner = extensionTrackOwnerKey(t, replyRouting.get()); itemOwner && itemOwner->valid()) {
                        updatesByKey.insert(*itemOwner, std::move(t));
                    }
                };
                if (const auto *root = std::get_if<ExtensionCatalogue::Item>(&res.content)) {
                    collectItem(*root);
                }
                for (const auto &child : res.detailItems) {
                    collectItem(child);
                }
                QVector<Track> updates;
                updates.reserve(updatesByKey.size());
                for (auto it = updatesByKey.begin(); it != updatesByKey.end(); ++it) {
                    updates.append(std::move(it.value()));
                }
                if (!updates.isEmpty() && guard->m_player && guard->m_player->mergeExtensionTrackMetadata(updates)) {
                    for (const Track &u : updates) {
                        guard->enrichExtensionTrackObservation(u);
                    }
                    if (guard->m_queueSession) {
                        guard->m_queueSession->scheduleQueueStateSave();
                    }
                }
            } else if (reply.status != Async::Status::Canceled) {
                for (const QString &key : attemptKeys) {
                    const int fails = ++guard->m_extensionBackfillFailCounts[key];
                    if (fails >= 2) {
                        guard->m_extensionBackfillAttempted.insert(key);
                        guard->m_extensionBackfillFailCounts.remove(key);
                    }
                }
                if (guard->m_extensionBackfillFailCounts.size() > 8000) {
                    guard->m_extensionBackfillFailCounts.clear();
                }
            }
            if (reply.status != Async::Status::Canceled) {
                guard->scheduleExtensionQueueBackfill(succeeded ? 250 : 2000);
            }
        });
}

void AppCore::propagatePreferenceToExtension(const Track &track, const QString &recordingSubject,
                                             const QString &preference, bool playbackCheckOnly)
{
    Q_UNUSED(recordingSubject);
    if (m_shutdownStarted || !m_extensions || !track.hasServiceSource()) return;
    const auto route = serviceRouting()->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
    const bool routed = route.status == ServiceRouteResult::Status::Routed;
    const auto ref = MediaRef::fromUri(routed ? route.uri : track.path);
    if (!ref || ref->extensionId.isEmpty() || ref->item.isEmpty()) return;
    if (!m_extensions->canSendTrackFeedback(ref->extensionId)) return;

    const QString extId = ref->extensionId;
    const QString itemKey = ref->item;
    const QString targetConnectionId = routed ? route.connectionId : track.extensionConnectionId;
    const bool usesConnections = m_extensions->extensionUsesConnections(extId);
    if (usesConnections) {
        const QString openConnectionId = m_extensions->activeConnectionId(extId);
        if (!routed || targetConnectionId.isEmpty() || openConnectionId.isEmpty() || openConnectionId != targetConnectionId) {
            qInfo("extension-feedback: skipping feedback for %s (%s)",
                  qPrintable(extId),
                  targetConnectionId.isEmpty() ? "occurrence is unpinned" : "occurrence connection is not open");
            return;
        }
    } else if (!targetConnectionId.isEmpty()) {
        qInfo("extension-feedback: skipping feedback for %s (extension does not use connections for pinned occurrence)",
              qPrintable(extId));
        return;
    }
    if (!routed) return;
    const QString cacheKey = extId + QLatin1Char('|') + targetConnectionId + QLatin1Char('|') + itemKey;

    QString desiredFeedback;
    QString desiredState;
    if (preference == QLatin1String("like")) {
        desiredFeedback = QStringLiteral("like");
        desiredState = QStringLiteral("like");
    } else if (preference == QLatin1String("dislike")) {
        if (m_extensionsWithoutDislike.contains(extId)) {
            desiredFeedback = QStringLiteral("clear");
            desiredState = QStringLiteral("indifferent");
        } else {
            desiredFeedback = QStringLiteral("dislike");
            desiredState = QStringLiteral("dislike");
        }
    } else {
        desiredFeedback = QStringLiteral("clear");
        desiredState = QStringLiteral("indifferent");
    }

    const QString cachedState = m_syncedServiceFeedback.value(cacheKey);
    const QString observedState = track.extensionLikeStatus.trimmed().toLower();
    const QString knownRemote = !cachedState.isEmpty() ? cachedState : observedState;

    if (playbackCheckOnly) {
        if (knownRemote == desiredState) return;
        if (desiredFeedback == QLatin1String("clear") && knownRemote.isEmpty()) return;
    }

    const QPointer<AppCore> guard(this);
    m_extensions->sendTrackFeedback(extId, itemKey, desiredFeedback,
        [guard, extId, itemKey, targetConnectionId, usesConnections, cacheKey, desiredFeedback, desiredState]
        (Async::Result<ExtensionTrackFeedbackResult> res) {
            if (!guard || guard->m_shutdownStarted) return;
            if (res.ok()) {
                if (guard->m_syncedServiceFeedback.size() >= 4000) {
                    guard->m_syncedServiceFeedback.clear();
                }
                guard->m_syncedServiceFeedback.insert(cacheKey, desiredState);
                return;
            }
            if (desiredFeedback == QLatin1String("dislike")) {
                const QString code = res.error.code.trimmed().toLower();
                const QString msg = res.error.message.trimmed().toLower();
                const bool dislikeUnsupported = code == QLatin1String("unsupported")
                    || code == QLatin1String("unsupported_feedback")
                    || code == QLatin1String("invalid_feedback")
                    || code == QLatin1String("not_supported")
                    || msg.contains(QLatin1String("dislike"));
                if (dislikeUnsupported && guard->m_extensions) {
                    guard->m_extensionsWithoutDislike.insert(extId);
                    if (usesConnections && guard->m_extensions->activeConnectionId(extId) != targetConnectionId) {
                        qInfo("extension-feedback: skipping fallback feedback for %s (occurrence connection is no longer open)",
                              qPrintable(extId));
                        return;
                    }
                    guard->m_extensions->sendTrackFeedback(extId, itemKey, QStringLiteral("clear"),
                        [guard, cacheKey](Async::Result<ExtensionTrackFeedbackResult> clearRes) {
                            if (guard && !guard->m_shutdownStarted && clearRes.ok()) {
                                if (guard->m_syncedServiceFeedback.size() >= 4000) {
                                    guard->m_syncedServiceFeedback.clear();
                                }
                                guard->m_syncedServiceFeedback.insert(cacheKey, QStringLiteral("indifferent"));
                            }
                        },
                        targetConnectionId);
                }
            }
        },
        targetConnectionId);
}

void AppCore::syncExtensionPreferenceOnPlayback(const Track &track,
                                                const muzaiten::domain::CoreStore *openedCore,
                                                std::string_view knownRecordingId)
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;
    if (m_shutdownStarted || !m_selectedHistory || !m_extensions || !track.hasServiceSource()) return;
    const auto route = serviceRouting()->routeTrack(track);
    if (route.status != ServiceRouteResult::Status::Routed) return;
    const auto ref = MediaRef::fromUri(route.uri);
    if (!ref || !m_extensions->canSendTrackFeedback(ref->extensionId)) return;

    std::optional<CoreStore> ownedCore;
    const CoreStore *core = openedCore;
    if (core == nullptr) {
        auto opened = CoreStore::open(m_selectedHistory->corePath());
        if (!opened) return;
        ownedCore.emplace(std::move(*opened));
        core = &*ownedCore;
    }
    const auto install = core->installation();
    if (!install || install->listener.empty()) return;

    std::string recording;
    if (track.localCatalogue && !track.localCatalogue->recording.isEmpty()) {
        recording = track.localCatalogue->recording.toStdString();
    } else if (!knownRecordingId.empty()) {
        recording.assign(knownRecordingId);
    } else if (openedCore == nullptr) {
        const auto match = resolveExtensionObservation(*core, *serviceRouting(), track);
        if (match.found()) recording = match.recordingId;
    }
    if (recording.empty()) return;

    const auto prefView = core->preferenceView(install->listener, recording);
    if (!prefView) return;
    if (prefView->state == PersonalState::Set && prefView->value) {
        const QString prefStr = *prefView->value == Preference::Like
            ? QStringLiteral("like")
            : QStringLiteral("dislike");
        propagatePreferenceToExtension(track, QString::fromStdString(recording), prefStr, /*playbackCheckOnly=*/true);
    } else if (prefView->state == PersonalState::Cleared) {
        const QString cacheKey = ref->extensionId + QLatin1Char('|') + route.connectionId + QLatin1Char('|') + ref->item;
        const QString cached = m_syncedServiceFeedback.value(cacheKey);
        const QString knownRemote = !cached.isEmpty() ? cached : track.extensionLikeStatus.trimmed().toLower();
        if (knownRemote == QLatin1String("like") || knownRemote == QLatin1String("dislike")) {
            propagatePreferenceToExtension(track, QString::fromStdString(recording),
                                           QStringLiteral("clear"), /*playbackCheckOnly=*/true);
        }
    }
}


muzaiten::runtime::SourceDecisions AppCore::playbackSources(const muzaiten::runtime::SourceWindow &window,
    const muzaiten::runtime::SourceAvailability &availability,
    const muzaiten::runtime::SourcePreferences &preferences) const
{
    Q_ASSERT(thread() == QThread::currentThread());
    const auto index = m_catalogueOwner ? m_catalogueOwner->sourceIndex() : nullptr;
    return muzaiten::runtime::decideSources(index, window, availability, preferences);
}

muzaiten::runtime::SourceAvailability AppCore::serviceAvailability(const muzaiten::runtime::SourceWindow &window,
    muzaiten::runtime::SourceAvailability base) const
{
    Q_ASSERT(thread() == QThread::currentThread());
    const auto index = m_catalogueOwner ? m_catalogueOwner->sourceIndex() : nullptr;
    const auto routing = serviceRouting();
    return muzaiten::runtime::populateServiceAvailability(index, window, *routing, std::move(base));
}

muzaiten::runtime::SourceDecisions AppCore::playbackSources(const muzaiten::runtime::SourceWindow &window,
    const muzaiten::runtime::SourcePreferences &preferences) const
{
    Q_ASSERT(thread() == QThread::currentThread());
    const auto index = m_catalogueOwner ? m_catalogueOwner->sourceIndex() : nullptr;
    const auto availability = muzaiten::runtime::populateServiceAvailability(index, window, *serviceRouting());
    return muzaiten::runtime::decideSources(index, window, availability, preferences);
}

std::shared_ptr<const ServiceRoutingTable> AppCore::serviceRouting() const
{
    return m_extensions ? m_extensions->serviceRouting() : ServiceRoutingTable::empty();
}

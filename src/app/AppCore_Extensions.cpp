#include "app/AppCoreInternal.h"
#include <cassert>
#include <charconv>
#include <cstdlib>
#include <format>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "native/Utf8.h"
#include "native/Json.h"
#include "native/ScopeGuard.h"
#include "scanner/FileTagCapture.h"

namespace muzaiten::app_core_detail {

void assignExtensionIdentity(Track &track, const muzaiten::domain::CoreStore *core,
                             const std::string &recording, const std::string &listing)
{
    using muzaiten::domain::AliasRelation;
    LocalCatalogueIdentity identity;
    identity.recording = recording;
    identity.observedRecording = identity.recording;
    identity.canonicalRecording = identity.recording;
    if (core) {
        const auto canonical = core->canonical(AliasRelation::SameAs, recording);
        if (canonical && !canonical->canonical.empty())
            identity.canonicalRecording = canonical->canonical;
    }
    track.localCatalogue = std::move(identity);
    if (!listing.empty()) track.extensionListingId = listing;
}

} // namespace muzaiten::app_core_detail

namespace {

using namespace muzaiten::app_core_detail;

void applyReleaseArtwork(Track &track, const std::string &albumKey, bool isPublic,
                         const ExtensionCatalogue::Artwork &art)
{
    if (albumKey.empty() || (!track.extensionAlbumKey.empty() && track.extensionAlbumKey != albumKey)
        || (!isPublic && (track.isPublicExtensionListing() || track.extensionConnectionId.empty()))) return;
    const std::string shaHex = art.sha256 ? muzaiten::native::toHex(*art.sha256) : std::string{};
    if (mergeExtensionArtwork(track, art.ref, shaHex,
            art.width.value_or(0), art.height.value_or(0), art.provisional, false,
            isPublic && !track.isPublicExtensionListing(), false)) {
        track.extensionAlbumKey = albumKey;
    }
}

bool applyExtensionArtworkReplacementQt(std::string &dstRef, std::string &dstSha, int &dstW, int &dstH,
                                        bool &dstProv, bool &dstDead,
                                        std::string_view srcRef, std::string_view srcSha,
                                        int srcW, int srcH, bool srcProv, bool srcDead,
                                        bool fresherLive = true)
{
    std::string ref = dstRef;
    std::string sha = dstSha;
    if (!applyExtensionArtworkReplacement(ref, sha, dstW, dstH, dstProv, dstDead,
            srcRef, srcSha, srcW, srcH, srcProv, srcDead, fresherLive)) {
        return false;
    }
    dstRef = ref;
    dstSha = sha;
    return true;
}

AppCore::PlayItemClass classifyCataloguePlayItemClass(ExtensionCatalogue::SubjectKind kind,
                                                      const std::string &collectionKind,
                                                      bool isDynamic)
{
    if (isDynamic || collectionKind == "generated"
        || kind == ExtensionCatalogue::SubjectKind::Playlist) {
        return AppCore::PlayItemClass::Collection;
    }
    return AppCore::PlayItemClass::Item;
}

using ExtensionCatalogue::ObservationScope;

// The first key is the current route. Retired pins are eligible only with
// routing proof that they belong to that same account.
std::vector<ExtensionTrackOwnerKey> artworkOwners(const std::string &uri, const std::string &extensionId,
                                             const std::string &connectionId, const ServiceRoutingTable *routing)
{
    const std::string uriStd = uri;
    const std::string extIdStd = extensionId;
    const std::string connIdStd = connectionId;
    const auto parsed = MediaRef::fromUri(uriStd);
    if (!parsed || parsed->extensionId != extIdStd || connectionId != muzaiten::native::trimUnicode(connectionId)) return {};
    if (connIdStd.empty()) return {{uriStd, ObservationScope::Public, extIdStd, {}}};
    const auto active = routing ? routing->connectionForAccountPin(extIdStd, connIdStd) : std::nullopt;
    std::vector<ExtensionTrackOwnerKey> keys;
    const auto add = [&](const std::string &pin) {
        const ExtensionTrackOwnerKey key{uriStd, ObservationScope::Account, extIdStd, pin};
        if (key.valid() && !(std::ranges::find(keys, key) != keys.end())) keys.push_back(key);
    };
    if (active && !active->empty()) {
        add(*active);
        if (const auto ext = routing->extension(extIdStd)) {
            add(ext->activeAccountId);
            for (const auto &pin : ext->activeAccountConnectionIds) add(pin);
        }
    }
    add(connIdStd);
    return keys;
}

} // namespace

std::optional<AppCore::PlayIntent> AppCore::parsePlayIntent(std::string_view value)
{
    const std::string norm = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(value));
    if (norm.empty() || norm == "default") return PlayIntent::Default;
    if (norm == "append") return PlayIntent::Append;
    if (norm == "replace") return PlayIntent::Replace;
    return std::nullopt;
}

std::string AppCore::queuePlayItemsMode() const
{
    if (!m_state) return "append";
    const std::string mode = muzaiten::native::toLowerAscii(
        muzaiten::native::trimUnicode(m_state->setting("queue.play.items", "append")));
    return mode == "replace" ? "replace" : "append";
}

std::string AppCore::queuePlayCollectionsMode() const
{
    if (!m_state) return "replace";
    const std::string mode = muzaiten::native::toLowerAscii(
        muzaiten::native::trimUnicode(m_state->setting("queue.play.collections", "replace")));
    return mode == "append" ? "append" : "replace";
}

muzaiten::native::Json AppCore::queuePlayConfigJson() const
{
    return muzaiten::native::Json{
        {"items", queuePlayItemsMode()},
        {"collections", queuePlayCollectionsMode()},
    };
}

AppCore::QueuePlacement AppCore::resolvePlayPlacement(PlayItemClass itemClass, PlayIntent intent,
                                                      bool singleTrack) const
{
    std::string mode;
    switch (intent) {
    case PlayIntent::Append:
        mode = "append";
        break;
    case PlayIntent::Replace:
        mode = "replace";
        break;
    case PlayIntent::Default:
        mode = itemClass == PlayItemClass::Item ? queuePlayItemsMode() : queuePlayCollectionsMode();
        break;
    }
    if (mode == "replace") {
        return QueuePlacement::Replace;
    }
    return singleTrack ? QueuePlacement::Play : QueuePlacement::Append;
}

void AppCore::submitCatalogueAction(ExtensionCatalogue::ActionSelection selection, muzaiten::native::Json input,
    std::function<void(muzaiten::native::Json)> reply, PlayIntent intent)
{
    using namespace ExtensionCatalogue;
    using muzaiten::native::Json;
    namespace nj = muzaiten::native;
    using enum Component::Action;
    const auto reject = [reply](const std::string &message) { reply(Json{{"error", message}}); };
    const auto checked = m_extensions->checkedCatalogueAction(selection);
    if (m_shutdownStarted || !checked) return reject("Catalogue action is stale or unavailable.");
    if (const auto error = queuePrecondition(Json{{"revision", static_cast<int64_t>(selection.revision)}});
        !error.empty()) return reject(error);
    if (checked->component.action != Invoke && input.is_object() && !input.empty())
        return reject("Unexpected catalogue action input.");
    if (checked->component.action == Rate || checked->component.action == Prefer) {
        if (!m_selectedHistory || !checked->item.isTrackLike() || checked->item.isBatchWrapper())
            return reject("Catalogue annotations need an accepted Core recording.");
        const auto core = muzaiten::domain::CoreStore::open(m_selectedHistory->corePath());
        if (!core) return reject("Core recordings are unavailable.");
        const auto routing = serviceRouting();
        const auto recording = resolveCatalogueItemObservation(
            *core, *routing, selection.session, checked->item,
            muzaiten::musicdata::RecordKind::Recording);
        if (!recording || recording->empty()) return reject("Unknown Core recording.");
        Track target;
        if (auto projected = projectTrackFromItem(selection.session.extension, selection.session.connection.id,
                                                  routing.get(), checked->item, false)) {
            target = std::move(*projected);
        } else {
            target.path = MediaRef{selection.session.extension,
                                   checked->item.source.ref.key}.toUri();
            applyEffectiveCatalogueScope(target, routing.get(), selection.session.extension,
                                         selection.session.connection.id, checked->item.source, /*playable=*/true);
        }
        return editPortableAnnotation(target, *recording, checked->component.preference,
                                      checked->component.rating, reply);
    }

    const auto submitTracks = [this, selection, reply, reject](std::vector<Track> tracks, QueuePlacement placement,
                                                               bool play = false,
                                                               std::optional<DynamicQueueContinuation> continuation = {}) {
        if (m_shutdownStarted || (placement != QueuePlacement::Replace && selection.revision != m_player->queueRevision()))
            return reject("Queue changed before the catalogue action completed.");
        if (tracks.empty()) return reject("Catalogue item has no playable source.");
        if (placement != QueuePlacement::Replace) {
            if (!m_queueSession->hasObservedLink()) m_queueSession->markQueueAsSpontaneous();
            m_queueSession->setPlaylistMirrorSuppressed(true);
        } else if (m_pendingRadioStart) {
            discardPendingRadioStart(/*emitEvent=*/true, /*closeStashedCatalogue=*/!continuation.has_value());
        }
        muzaiten::native::ScopedValueRollback setting(m_settingDynamicQueue, placement == QueuePlacement::Replace && continuation.has_value());
        auto receipt = submitQueueTracks(tracks, placement, play);
        m_queueSession->setPlaylistMirrorSuppressed(false);
        if (placement == QueuePlacement::Replace) {
            if (continuation && !m_player->queue().empty()) {
                installDynamicQueueContinuation(std::move(*continuation));
            } else {
                clearDynamicQueueContinuation();
            }
        }
        receipt["status"] = ipcStatus();
        reply(receipt);
    };

    const auto enqueue = [submitTracks, selection, reject, item = checked->item,
                          routing = serviceRouting()](QueuePlacement placement, bool play = false) {
        auto track = projectTrackFromItem(selection.session.extension, selection.session.connection.id,
                                          routing.get(), item, true);
        if (!track) return reject("Catalogue item has no playable source.");
        submitTracks({std::move(*track)}, placement, play);
    };

    if (checked->component.action == Invoke) {
        const bool isStartRadio = checked->component.target == "start-radio";
        const bool isPlayCollection = checked->component.target == "play-collection";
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
             extId = actionSession.extension, connId = actionSession.connection.id](Json result) {
                if (isStartRadio && (m_shutdownStarted || revision != m_player->queueRevision()
                    || playing != m_player->currentOccurrenceId()))
                    return reply(Json{{"error", "Queue changed before radio started."}});
                const std::string queue = nj::getString(result, "queue");
                const bool isEnqueue = queue == "enqueue";
                const bool isPlayNext = queue == "play-next";
                const bool isPlayNow = queue == "play-now";
                if (!isEnqueue && !isPlayNext && !isPlayNow) return reply(std::move(result));
                const auto rawItems = nj::getArrayOrEmpty(result, "items");
                if (rawItems.empty()) {
                    if (isEnqueue) return enqueue(QueuePlacement::Append, false);
                    if (isPlayNext) return enqueue(QueuePlacement::Next, false);
                    const auto itemClass = classifyCataloguePlayItemClass(
                        subjectKind,
                        nj::getString(result, "collection_kind"),
                        nj::getBool(result, "is_dynamic"));
                    const auto placement = isStartRadio
                        ? QueuePlacement::Replace
                        : resolvePlayPlacement(itemClass, intent, itemClass == PlayItemClass::Item);
                    return enqueue(placement, true);
                }
                std::vector<Track> tracks;
                tracks.reserve(static_cast<std::ptrdiff_t>(rawItems.size()));
                const auto actionRouting = serviceRouting();
                const std::string extIdStd = extId;
                const std::string connIdStd = connId;
                for (const auto &obj : rawItems) {
                    if (!obj.is_object()) continue;
                    const std::string itemKey = nj::getString(obj, "item");
                    Track track;
                    track.title = muzaiten::native::trimUnicode(nj::getString(obj, "title"));
                    if (itemKey.empty() || track.title.empty()) continue;
                    const std::string itemKeyStd = itemKey;
                    track.path = MediaRef{extIdStd, itemKeyStd}.toUri();
                    const std::string itemScope = muzaiten::native::trimUnicode(nj::getString(obj, "scope"));
                    const std::string itemService = muzaiten::native::trimUnicode(nj::getString(obj, "service"));
                    const std::string itemListing = muzaiten::native::trimUnicode(nj::getString(obj, "listing"));
                    if (!itemListing.empty()) track.extensionListingId = itemListing;
                    applyEffectiveActionItemScope(track, actionRouting.get(), extIdStd, connIdStd,
                                                  itemScope, itemService, itemKeyStd, itemListing);
                    track.artistName = muzaiten::native::trimUnicode(nj::getString(obj, "artist"));
                    track.albumArtistName = muzaiten::native::trimUnicode(nj::getString(obj, "album_artist"));
                    track.albumTitle = muzaiten::native::trimUnicode(nj::getString(obj, "album"));
                    track.date = muzaiten::native::trimUnicode(nj::getString(obj, "date"));
                    track.codec = muzaiten::native::trimUnicode(nj::getString(obj, "codec"));
                    track.durationMs = std::max<std::int64_t>(0, nj::getInt64(obj, "duration_ms"));
                    track.trackNumber = std::max(0, nj::getInt(obj, "track_number"));
                    track.discNumber = std::max(0, nj::getInt(obj, "disc_number"));
                    track.sampleRateHz = std::max(0, nj::getInt(obj, "sample_rate_hz"));
                    track.bitDepth = std::max(0, nj::getInt(obj, "bit_depth"));
                    track.channels = std::max(0, nj::getInt(obj, "channels"));
                    const std::string likeStatus = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(obj, "like_status")));
                    if (likeStatus == "like" || likeStatus == "dislike"
                        || likeStatus == "indifferent") {
                        track.extensionLikeStatus = likeStatus;
                    }
                    track.extensionAlbumKey = muzaiten::native::trimUnicode(nj::getString(obj, "album_key"));
                    track.extensionArtistKey = muzaiten::native::trimUnicode(nj::getString(obj, "artist_key"));
                    const std::string isrc = muzaiten::native::trimUnicode(nj::getString(obj, "isrc"));
                    if (!isrc.empty() && isrc.size() <= 32 && !isrc.contains("://"))
                        track.isrc = isrc;
                    if (const auto art = nj::getObjectOrEmpty(obj, "artwork"); !art.empty()) {
                        track.extensionArtworkRef = nj::getString(art, "ref");
                        track.extensionArtworkSha256 = nj::getString(art, "sha256");
                        track.extensionArtworkWidth = std::max(0, nj::getInt(art, "w"));
                        track.extensionArtworkHeight = std::max(0, nj::getInt(art, "h"));
                        track.extensionArtworkProvisional = nj::getBool(art, "provisional");
                    }
                    if (isPlayCollection && subjectKind == SubjectKind::Release && subjectArtwork) {
                        applyReleaseArtwork(track, subjectRef.key, publicArt, *subjectArtwork);
                    }
                    tracks.push_back(std::move(track));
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
                            nj::getString(result, "collection_kind"),
                            nj::getBool(result, "is_dynamic"));
                        placement = resolvePlayPlacement(itemClass, intent,
                                                         tracks.size() == 1 && itemClass == PlayItemClass::Item);
                    }
                }
                std::optional<DynamicQueueContinuation> cont;
                const std::string nextWire = nj::getString(result, "next");
                if (placement == QueuePlacement::Replace && !nextWire.empty() && !subjectRef.key.empty()) {
                    const auto seeded = m_extensions->seedDetailContinuationCursor(
                        m_dynamicQueueOwner, actionSession, subjectRef, subjectKind, 50, nextWire,
                        isStartRadio ? Json::object() : result);
                    if (!seeded.empty()) {
                        DynamicQueueContinuation c;
                        c.extensionId = extId;
                        c.connection = actionSession.connection;
                        c.detailRef = subjectRef;
                        c.detailKind = subjectKind;
                        c.nextCursor = seeded;
                        c.limit = 50;
                        c.kind = isStartRadio || nj::getBool(result, "is_dynamic")
                            ? "generated"
                            : nj::getString(result, "collection_kind", "unknown");
                        cont = std::move(c);
                    }
                }
                if (isStartRadio && placement == QueuePlacement::Replace) {
                    const std::string seed = MediaRef{extIdStd, subjectRef.key}.toUri();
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
    std::function<void(muzaiten::native::Json)> reply, std::string observedRevision, PlayIntent intent)
{
    using namespace ExtensionCatalogue;
    using muzaiten::native::Json;
    namespace nj = muzaiten::native;
    const auto reject = [reply](const std::string &message) { reply(Json{{"error", message}}); };
    if (m_shutdownStarted || !m_extensions) return reject("Catalogue runtime is unavailable.");

    const auto directRouting = serviceRouting();
    const auto trackFromItem = [directRouting](const Session &session, const Item &item) -> std::optional<Track> {
        return projectTrackFromItem(session.extension, session.connection.id, directRouting.get(), item, true);
    };

    const auto submitTracks = [this, reply, reject](std::vector<Track> tracks, QueuePlacement placement,
                                                    bool play = false,
                                                    int startIndex = 0,
                                                    std::optional<DynamicQueueContinuation> continuation = {},
                                                    const Json &observed = Json::object(), const std::vector<std::string> &keys = {},
                                                    const std::vector<std::ptrdiff_t> &sourceRows = {}) {
        if (m_shutdownStarted) return reject("Runtime is shutting down.");
        if (tracks.empty()) return reject("Selected items have no playable source.");
        if (placement == QueuePlacement::Replace && m_pendingRadioStart) {
            discardPendingRadioStart(/*emitEvent=*/true, /*closeStashedCatalogue=*/!continuation.has_value());
        }
        if (placement == QueuePlacement::Replace && !m_queueSession->detachObservedQueue())
            return reject("Could not save the playlist draft.");
        if (placement != QueuePlacement::Replace) {
            if (!m_queueSession->hasObservedLink()) m_queueSession->markQueueAsSpontaneous();
            m_queueSession->setPlaylistMirrorSuppressed(true);
        } else if (m_pendingRadioStart) {
            discardPendingRadioStart(/*emitEvent=*/true, /*closeStashedCatalogue=*/!continuation.has_value());
        }
        muzaiten::native::ScopedValueRollback setting(m_settingDynamicQueue, placement == QueuePlacement::Replace && continuation.has_value());
        auto receipt = submitQueueTracks(tracks, placement, play, startIndex);
        if (placement == QueuePlacement::Replace && observed.is_object() && !observed.empty()) {
            m_queueSession->linkObserved(observed, keys, sourceRows);
        }
        m_queueSession->setPlaylistMirrorSuppressed(false);
        if (placement == QueuePlacement::Replace) {
            if (continuation && !m_player->queue().empty()) {
                installDynamicQueueContinuation(std::move(*continuation));
            } else {
                clearDynamicQueueContinuation();
            }
        }
        receipt["status"] = ipcStatus();
        reply(receipt);
    };

    if (selection.action == "play_now"
        || selection.action == "play_next"
        || selection.action == "enqueue") {
        const auto resolved = m_extensions->resolveDirectCatalogueItems(selection);
        if (!resolved || resolved->empty())
            return reject("Selected items are stale or unavailable.");
        std::vector<Track> tracks;
        tracks.reserve(resolved->size());
        int mappedStart = 0;
        std::vector<std::string> occurrenceKeys;
        std::vector<std::ptrdiff_t> sourceRows;
        for (int i = 0; i < static_cast<int>(resolved->size()); ++i) {
            if (auto t = trackFromItem(selection.session, resolved->at(i))) {
                if (i == selection.startIndex) mappedStart = static_cast<int>(tracks.size());
                occurrenceKeys.push_back(resolved->at(i).occurrenceKey);
                sourceRows.push_back(i < static_cast<int>(selection.items.size()) ? selection.items.at(i).row.value_or(-1) : -1);
                tracks.push_back(std::move(*t));
            }
        }
        const bool isPlayNow = selection.action == "play_now";
        QueuePlacement placement = QueuePlacement::Append;
        if (selection.action == "play_next") {
            placement = QueuePlacement::Next;
        } else if (isPlayNow) {
            const bool isGenerated = selection.continuationDynamic
                || selection.collectionKind == "generated";
            const bool isPlaylistDetail = selection.detail
                && selection.continuationDetailKind == SubjectKind::Playlist;
            const bool isLikedCollection = !selection.detail
                && tracks.size() > 1
                && muzaiten::native::equalsIgnoreCaseAscii(selection.continuationDestination, "liked");
            const PlayItemClass itemClass = (isGenerated || isPlaylistDetail || isLikedCollection)
                ? PlayItemClass::Collection
                : PlayItemClass::Item;
            const bool singleTrack = tracks.size() == 1 && itemClass == PlayItemClass::Item;
            placement = resolvePlayPlacement(itemClass, intent, singleTrack);
        }
        std::optional<DynamicQueueContinuation> cont;
        if (placement == QueuePlacement::Replace && !selection.continuationNext.empty()) {
            const auto forkedCursor = m_extensions->forkCatalogueCursor(
                m_dynamicQueueOwner, selection.route, selection.detail, selection.continuationNext);
            if (!forkedCursor.empty()) {
                DynamicQueueContinuation c;
                c.extensionId = selection.session.extension;
                c.connection = selection.session.connection;
                c.destination = selection.continuationDestination;
                c.search = selection.continuationSearch;
                c.detailRef = selection.continuationDetailRef;
                c.detailKind = selection.continuationDetailKind;
                c.nextCursor = forkedCursor;
                c.limit = std::clamp(selection.continuationLimit, 1, 200);
                c.kind = selection.continuationDynamic ? "generated" : selection.collectionKind;
                if (c.kind.empty()) c.kind = "unknown";
                cont = std::move(c);
            }
        }
        Json observed = Json::object();
        if (placement == QueuePlacement::Replace && selection.detail && !observedRevision.empty() && selection.continuationDetailRef
            && selection.continuationDetailKind == SubjectKind::Playlist) {
            const auto &ref = *selection.continuationDetailRef;
            const auto provider = ObservedPlayback::activeProvider(*directRouting, selection.session.extension);
            if (provider && provider->activeConnectionId == selection.session.connection.id)
                observed = ObservedPlaylists(m_stores.profile()).lookup(
                    ref.service, provider->activeAccountId,
                    ref.key);
            if (nj::getString(observed, "extension") != selection.session.extension
                || nj::getString(observed, "latest_observation") != observedRevision)
                observed = Json::object();
            if (cont && !observed.empty() && cont->kind != "generated") {
                cont->observedId = nj::getString(observed, "id");
                cont->observedRevision = observedRevision;
                cont->observedSession = selection.session;
            }
            // A row coordinate proves identity only in the selected source revision.
            if (nj::getString(observed, "revision") != observedRevision && (std::ranges::find(occurrenceKeys, std::string{}) != occurrenceKeys.end()))
                observed = Json::object();
        }
        submitTracks(std::move(tracks), placement, isPlayNow, mappedStart, std::move(cont), observed, occurrenceKeys, sourceRows);
        return;
    }

    const auto session = selection.session;
    const bool isStartRadio = selection.action == "start-radio";
    const bool isPlayCollection = selection.action == "play-collection";
    const Reference subjectRef = selection.items.empty() ? Reference{} : selection.items.front().subject;
    SubjectKind subjectKind = (subjectRef.item == "release"
                               || subjectRef.item == "release_group"
                               || subjectRef.item == "album")
        ? SubjectKind::Release
        : (subjectRef.item == "artist"
               ? SubjectKind::Artist
               : ((subjectRef.item == "recording" || subjectRef.item == "track")
                      ? SubjectKind::Recording
                      : SubjectKind::Playlist));
    bool publicArt = false;
    std::optional<ExtensionCatalogue::Artwork> subjectArtwork;
    if (const auto resolvedSubject = m_extensions->resolveDirectCatalogueItems(selection);
        resolvedSubject && !resolvedSubject->empty()) {
        subjectKind = resolvedSubject->front().kind;
        subjectArtwork = resolvedSubject->front().artwork;
        const auto routing = serviceRouting();
        publicArt = isEffectivePublicCatalogueSource(*routing, session.extension, resolvedSubject->front().source)
            && isPublicCatalogueSubject(routing->declaredServices(session.extension), resolvedSubject->front());
    } else if (selection.detail) {
        subjectKind = selection.continuationDetailKind;
    }
    m_extensions->invokeDirectCatalogueAction(std::move(selection),
        [this, submitTracks, reply, isStartRadio, isPlayCollection, session, subjectRef, subjectKind,
         subjectArtwork, publicArt, intent,
         revision = m_player->queueRevision(), playing = m_player->currentOccurrenceId(),
         extId = session.extension, connId = session.connection.id](Json result) {
            if (isStartRadio && (m_shutdownStarted || revision != m_player->queueRevision()
                || playing != m_player->currentOccurrenceId()))
                return reply(Json{{"error", "Queue changed before radio started."}});
            const std::string queue = nj::getString(result, "queue");
            const bool isEnqueue = queue == "enqueue";
            const bool isPlayNext = queue == "play-next";
            const bool isPlayNow = queue == "play-now";
            if (!isEnqueue && !isPlayNext && !isPlayNow) return reply(std::move(result));
            const auto rawItems = nj::getArrayOrEmpty(result, "items");
            if (rawItems.empty()) return reply(Json{{"error", "Extension returned no playable tracks."}});
            std::vector<Track> tracks;
            tracks.reserve(static_cast<std::ptrdiff_t>(rawItems.size()));
            const auto actionRouting = serviceRouting();
            const std::string extIdStd = extId;
            const std::string connIdStd = connId;
            for (const auto &obj : rawItems) {
                if (!obj.is_object()) continue;
                const std::string itemKey = nj::getString(obj, "item");
                Track track;
                track.title = muzaiten::native::trimUnicode(nj::getString(obj, "title"));
                if (itemKey.empty() || track.title.empty()) continue;
                const std::string itemKeyStd = itemKey;
                track.path = MediaRef{extIdStd, itemKeyStd}.toUri();
                const std::string itemScope = muzaiten::native::trimUnicode(nj::getString(obj, "scope"));
                const std::string itemService = muzaiten::native::trimUnicode(nj::getString(obj, "service"));
                const std::string itemListing = muzaiten::native::trimUnicode(nj::getString(obj, "listing"));
                if (!itemListing.empty()) track.extensionListingId = itemListing;
                applyEffectiveActionItemScope(track, actionRouting.get(), extIdStd, connIdStd,
                                              itemScope, itemService, itemKeyStd, itemListing);
                track.artistName = muzaiten::native::trimUnicode(nj::getString(obj, "artist"));
                track.albumArtistName = muzaiten::native::trimUnicode(nj::getString(obj, "album_artist"));
                track.albumTitle = muzaiten::native::trimUnicode(nj::getString(obj, "album"));
                track.date = muzaiten::native::trimUnicode(nj::getString(obj, "date"));
                track.codec = muzaiten::native::trimUnicode(nj::getString(obj, "codec"));
                track.durationMs = std::max<std::int64_t>(0, nj::getInt64(obj, "duration_ms"));
                track.trackNumber = std::max(0, nj::getInt(obj, "track_number"));
                track.discNumber = std::max(0, nj::getInt(obj, "disc_number"));
                track.sampleRateHz = std::max(0, nj::getInt(obj, "sample_rate_hz"));
                track.bitDepth = std::max(0, nj::getInt(obj, "bit_depth"));
                track.channels = std::max(0, nj::getInt(obj, "channels"));
                const std::string likeStatus = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(obj, "like_status")));
                if (likeStatus == "like" || likeStatus == "dislike"
                    || likeStatus == "indifferent") {
                    track.extensionLikeStatus = likeStatus;
                }
                track.extensionAlbumKey = muzaiten::native::trimUnicode(nj::getString(obj, "album_key"));
                track.extensionArtistKey = muzaiten::native::trimUnicode(nj::getString(obj, "artist_key"));
                const std::string isrc = muzaiten::native::trimUnicode(nj::getString(obj, "isrc"));
                if (!isrc.empty() && isrc.size() <= 32 && !isrc.contains("://"))
                    track.isrc = isrc;
                if (const auto art = nj::getObjectOrEmpty(obj, "artwork"); !art.empty()) {
                    track.extensionArtworkRef = nj::getString(art, "ref");
                    track.extensionArtworkSha256 = nj::getString(art, "sha256");
                    track.extensionArtworkWidth = std::max(0, nj::getInt(art, "w"));
                    track.extensionArtworkHeight = std::max(0, nj::getInt(art, "h"));
                    track.extensionArtworkProvisional = nj::getBool(art, "provisional");
                }
                if (isPlayCollection && subjectKind == SubjectKind::Release && subjectArtwork) {
                    applyReleaseArtwork(track, subjectRef.key, publicArt, *subjectArtwork);
                }
                tracks.push_back(std::move(track));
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
                        nj::getString(result, "collection_kind"),
                        nj::getBool(result, "is_dynamic"));
                    placement = resolvePlayPlacement(itemClass, intent,
                                                     tracks.size() == 1 && itemClass == PlayItemClass::Item);
                }
            }
            std::optional<DynamicQueueContinuation> cont;
            const std::string nextWire = nj::getString(result, "next");
            if (placement == QueuePlacement::Replace && !nextWire.empty() && !subjectRef.key.empty()) {
                const auto seeded = m_extensions->seedDetailContinuationCursor(
                    m_dynamicQueueOwner, session, subjectRef, subjectKind, 50, nextWire,
                    isStartRadio ? Json::object() : result);
                if (!seeded.empty()) {
                    DynamicQueueContinuation c;
                    c.extensionId = extId;
                    c.connection = session.connection;
                    c.detailRef = subjectRef;
                    c.detailKind = subjectKind;
                    c.nextCursor = seeded;
                    c.limit = 50;
                    c.kind = isStartRadio || nj::getBool(result, "is_dynamic")
                        ? "generated"
                        : nj::getString(result, "collection_kind", "unknown");
                    cont = std::move(c);
                }
            }
            if (isStartRadio && placement == QueuePlacement::Replace) {
                const std::string seed = MediaRef{extIdStd, subjectRef.key}.toUri();
                return reply(installServiceRadio(std::move(tracks), seed, session, std::move(cont)));
            }
            submitTracks(std::move(tracks), placement, isPlayNow, 0, std::move(cont));
        });
}


std::expected<AppCore::ExtensionAdmission, std::string> AppCore::prepareExtensionAdmission(Track track)
{
    using namespace muzaiten::domain;
    if (m_shutdownStarted || !m_selectedHistory || !m_catalogueOwner)
        return std::unexpected("Core extension track admission is unavailable");

    const auto routing = serviceRouting();
    std::optional<MediaRef> ref;
    ServiceRouteResult route;
    if (track.hasServiceSource()) {
        route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
        if (route.status == ServiceRouteResult::Status::Routed) ref = MediaRef::fromUri(route.uri);
    }
    if (!ref) ref = MediaRef::fromUri(track.path);
    if (!ref) return std::unexpected("Track is not a valid extension media item");
    track.path = ref->toUri();

    const auto core = CoreStore::open(m_selectedHistory->corePath());
    if (!core) return std::unexpected("Core store is unavailable");
    const auto match = resolveExtensionObservation(*core, *routing, track);
    if (match.collisionRefused) return std::unexpected("observation_identity_collision");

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
            if (accountTrack.extensionConnectionId.empty() && !match.account.empty()
                && match.account != "media"
                && match.account != ExtensionCatalogue::extensionOwnerAccountToken) {
                accountTrack.extensionConnectionId = match.account;
            }
            owner = extensionTrackOwnerKey(accountTrack, routing.get());
        }
        assignExtensionIdentity(track, &*core, match.recordingId, match.listingId);
        return ExtensionAdmission{std::move(track), std::move(owner), {}};
    }
    if (track.localCatalogue && !track.localCatalogue->recording.empty()) {
        const auto &recording = track.localCatalogue->recording;
        if (const auto held = core->find(recording); held && *held) {
            assignExtensionIdentity(track, &*core, recording, track.extensionListingId);
            return ExtensionAdmission{std::move(track), std::move(owner), {}};
        }
    }
    if (!m_extensions) return std::unexpected("Extension host is unavailable");
    auto prepared = m_extensions->prepareExtensionTrackObservation(track);
    if (!prepared) return std::unexpected(prepared.error());
    if (const auto *selection = prepared->selection()) {
        const auto domScope = selection->domainEffectiveScope();
        const auto scope = domScope == muzaiten::domain::ObservationScope::Public
            ? ExtensionCatalogue::ObservationScope::Public
            : ExtensionCatalogue::ObservationScope::Account;
        owner = ExtensionTrackOwnerKey{track.path, scope, ref->extensionId,
            scope == ExtensionCatalogue::ObservationScope::Public
                ? std::string{}
                : selection->domainSubjectIdentity().account};
    }
    return ExtensionAdmission{std::move(track), std::move(owner), std::move(*prepared)};
}

void AppCore::patchAdmittedExtensionTrack(const ExtensionAdmission &admission)
{
    if (m_player && admission.owner && admission.owner->valid() && admission.track.localCatalogue)
        m_player->patchExtensionIdentity(*admission.owner, *admission.track.localCatalogue, admission.track.extensionListingId);
}

void AppCore::admitExtensionTracks(muzaiten::native::AliveToken requester, std::vector<Track> tracks, LocalFileAdmissionReply reply,
    std::function<bool()> cancelled)
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;
    const muzaiten::native::AliveToken interest = requester.valid() ? std::move(requester) : m_alive.token();
    auto failImmediate = [interest, &reply](const std::string &message) {
        if (interest && reply) reply({{}, message});
    };
    if (m_shutdownStarted || !m_selectedHistory || !m_catalogueOwner) {
        failImmediate("Core extension track admission is unavailable");
        return;
    }
    if (tracks.empty()) {
        if (interest && reply) reply({});
        return;
    }
    if (tracks.size() > 5000) {
        failImmediate("Too many extension tracks requested for admission");
        return;
    }

    struct State {
        std::vector<Track> tracks;
        std::vector<LocalFileAdmissionItem> items;
        std::ptrdiff_t next = 0;
        std::function<bool()> cancelled;
        LocalFileAdmissionReply reply;
        muzaiten::native::AliveToken interest;
        std::optional<DomainRequest> activeRequest;
        muzaiten::native::ScopedConnection cancelWatcher;
        ~State() {
            cancelWatcher.disconnect();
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
        state->cancelWatcher.disconnect();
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
            finish({{}, "Cancelled"});
            return;
        }
        while (state->next < static_cast<std::ptrdiff_t>(state->tracks.size())) {
            if (isCancelled()) {
                finish({{}, "Cancelled"});
                return;
            }
            const std::ptrdiff_t idx = state->next++;
            state->items[idx].path = state->tracks.at(idx).path;
            auto prepared = prepareExtensionAdmission(state->tracks.at(idx));
            if (isCancelled()) {
                finish({{}, "Cancelled"});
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
            CoreCommand command{muzaiten::native::randomUuidV4(),
                std::move(*prepared->command), {}};
            prepared->command.reset();
            const auto sent = m_catalogueOwner->submit(m_alive.token(), std::move(command),
                [this, state, liveStep, finish, idx, prepared = std::move(*prepared)](CoreResult<CoreCommandOutcome> outcome) mutable {
                    state->cancelWatcher.disconnect();
                    state->activeRequest.reset();
                    if (m_shutdownStarted || (state->cancelled && state->cancelled())) {
                        finish({{}, "Cancelled"});
                        return;
                    }
                    if (!outcome) {
                        state->items[idx].error = outcome.error().detail;
                    } else if (!outcome->observation || outcome->observation->subject.empty()) {
                        state->items[idx].error = "Extension recording was not returned after admission";
                    } else if (const auto admittedCore = CoreStore::open(m_selectedHistory->corePath())) {
                        const auto &obs = *outcome->observation;
                        assignExtensionIdentity(prepared.track, &*admittedCore, obs.subject, obs.listing);
                        patchAdmittedExtensionTrack(prepared);
                        state->items[idx].track = std::move(prepared.track);
                    } else {
                        state->items[idx].error = "Core store is unavailable";
                    }
                    if (liveStep && *liveStep) (*liveStep)();
                });
            if (!sent) {
                state->items[idx].error = sent.error().detail;
                continue;
            }
            state->activeRequest = *sent;
            if (state->cancelled) {
                if (state->cancelled()) {
                    state->activeRequest->cancel();
                } else if (m_player != nullptr) {
                    state->cancelWatcher = m_player->queueChanged.connectScoped(m_alive.token(), [state]() {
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

void AppCore::admitLocalFiles(muzaiten::native::AliveToken requester, std::vector<std::string> paths, LocalFileAdmissionReply reply,
    std::function<bool()> cancelled)
{
    using namespace muzaiten::domain;
    const muzaiten::native::AliveToken interest = requester.valid() ? std::move(requester) : m_alive.token();
    auto failImmediate = [interest, &reply](const std::string &message) {
        if (interest && reply) reply({{}, message});
    };
    if (m_shutdownStarted || !m_selectedHistory || !m_catalogueOwner) {
        failImmediate("Core local file admission is unavailable");
        return;
    }
    if (paths.empty()) {
        if (interest && reply) reply({});
        return;
    }
    if (paths.size() > 5000) {
        failImmediate("Too many local files requested for admission");
        return;
    }

    struct PreparedItem {
        std::string requestedPath{};
        std::string cleanedPath{};
        std::optional<Track> resolvedTrack{};
        std::optional<AdmitAdHocLocalFile> command{};
        std::optional<Track> readTrack{};
        std::string error{};
    };

    ++m_activeAdHocAdmissions;
    auto shutdownCancel = m_adHocAdmissionCancel;
    const auto isCancelled = [shutdownCancel, cancelled = std::move(cancelled)]() {
        return (shutdownCancel && shutdownCancel->load(std::memory_order_acquire))
            || (cancelled && cancelled());
    };
    auto finishRequest = [this, interest, reply = std::move(reply)](LocalFileAdmissionResult result) mutable {
        assert(m_activeAdHocAdmissions > 0);
        if (--m_activeAdHocAdmissions == 0) {
            if (auto drained = std::exchange(m_adHocAdmissionsDrained, {})) drained();
        }
        if (interest && reply) reply(std::move(result));
    };

    const auto corePath = m_selectedHistory->corePath();
    const auto enabledRoots = LocalCatalogue::configuredLocalRoots(*m_database, {});

    auto prepared = std::make_shared<std::vector<PreparedItem>>();
    prepared->reserve(static_cast<std::size_t>(paths.size()));
    for (const std::string &path : paths) {
        PreparedItem item;
        item.requestedPath = path;
        prepared->push_back(std::move(item));
    }

    auto readWitness = [](const std::string &native,
                          const std::optional<std::vector<std::string>> &roots,
                          std::string &error) -> std::optional<ScanReadWitness> {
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

    auto *loop = m_loop;
    const auto life = m_alive.token();
    muzaiten::native::ThreadPool::global().submitDetached(
        [this, loop, life, corePath, enabledRoots, prepared,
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
            const std::string reqStd = item.requestedPath;
            if (reqStd.empty() || TrackJson::publicPath(reqStd) != reqStd
                || isExtensionMedia(reqStd)) {
                item.error = "invalid local file path.";
                continue;
            }
            const std::string cleaned = absoluteFilePath(item.requestedPath);
            if (cleaned.empty() || !cleaned.starts_with('/') || cleaned.starts_with("//")
                || cleaned.contains('\0')) {
                item.error = "invalid local file path.";
                continue;
            }
            const std::string native = cleaned;
            if (native.empty() || native.size() > 4096 || LocalCatalogue::representablePath(native) != native) {
                item.error = "file path isn't supported.";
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
                        matched = LocalCatalogue::projectLocalFile(capture, native).first;
                        auto &identity = matched.localCatalogue.emplace();
                        identity.observedRecording = core->standingRecording(capture.id, capture.recording)
                            .value_or(std::string(capture.recording));
                        if (!memberships.empty()) {
                            identity.recording = memberships.front().recording;
                            identity.canonicalRecording = memberships.front().canonicalRecording;
                        } else if (!capture.recording.empty()) {
                            identity.recording = identity.observedRecording;
                            if (const auto canon = core->canonical(AliasRelation::SameAs, capture.recording))
                                identity.canonicalRecording = canon->canonical;
                            else
                                identity.canonicalRecording = capture.recording;
                        }
                        if (!identity.recording.empty()) {
                            const auto &subject = !identity.canonicalRecording.empty()
                                ? identity.canonicalRecording
                                : identity.recording;
                            applyPersonalRating(*core, *install, matched, subject);
                        }
                    });
                if (lookup && *lookup == LocalCatalogueFileLookup::Matched && matched.localFile
                    && matched.localCatalogue && !matched.localCatalogue->recording.empty()) {
                    item.resolvedTrack = std::move(matched);
                    continue;
                }
            }

            Track readTrack;
            MetadataBlob::FullMetadata fullMetadata;
            const auto observed = reader.readObserved(
                native, witness->signature, readTrack, fullMetadata, /*rejectSymlinkAncestors=*/true);
            if (!observed || !readTrack.scanError.empty()
                || (readTrack.sampleRateHz <= 0 && readTrack.channels <= 0)) {
                item.error = !readTrack.scanError.empty()
                    ? readTrack.scanError
                    : "file isn't playable audio.";
                continue;
            }
            const auto encoded = MetadataBlob::encode(fullMetadata);
            constexpr std::size_t maxArchiveBytes = 256 * 1024;
            if (encoded.data.empty() || encoded.data.size() > maxArchiveBytes
                || encoded.rawSize > static_cast<std::int64_t>(maxArchiveBytes)) {
                item.error = "file metadata is too large.";
                continue;
            }
            readTrack.path = native;
            readTrack.parentDir = parentDirPath(cleaned);
            readTrack.filename = fileNameOf(cleaned);
            readTrack.fileSize = observed->signature.size;
            readTrack.fileMtime = observed->signature.mtimeSeconds;
            readTrack.fullMetadataBlob = encoded.data;
            readTrack.fullMetadataRawSize = encoded.rawSize;
            readTrack.missing = false;
            readTrack.scanError.clear();
            const auto adHocProof = binding::readAdHocContentProof(native, *observed);
            item.command.emplace(AdmitAdHocLocalFile{
                native, *observed, muzaiten::scanner::fileTagCaptureFromTrack(readTrack), enabledRoots, adHocProof});
            item.readTrack = std::move(readTrack);
        }

        core.reset();
        muzaiten::native::postGuarded(*loop, life, [this, life, corePath, prepared, isCancelled,
                                                    applyPersonalRating,
                                                    finishRequest = std::move(finishRequest)]() mutable {
            if (!life) return;
            if (m_shutdownStarted || !m_catalogueOwner || isCancelled()) {
                finishRequest({{}, "Ad-hoc file admission cancelled"});
                return;
            }
            auto finishHolder = std::make_shared<decltype(finishRequest)>(std::move(finishRequest));
            auto pump = std::make_shared<std::function<void(std::size_t, int)>>();
            *pump = [this, life, corePath, prepared, isCancelled, applyPersonalRating,
                     finishHolder, pump](std::size_t index, int busyRetries) mutable {
                if (!life) {
                    *pump = {};
                    return;
                }
                if (m_shutdownStarted || !m_catalogueOwner || isCancelled()) {
                    (*finishHolder)({{}, "Ad-hoc file admission cancelled"});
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
                    out.items.reserve(static_cast<std::ptrdiff_t>(prepared->size()));
                    for (auto &item : *prepared) {
                        if (item.resolvedTrack && item.resolvedTrack->localCatalogue && hydrateCore && hydrateInstall
                            && item.command) {
                            const auto &cat = *item.resolvedTrack->localCatalogue;
                            const auto &subject = !cat.canonicalRecording.empty()
                                ? cat.canonicalRecording
                                : cat.recording;
                            applyPersonalRating(*hydrateCore, *hydrateInstall, *item.resolvedTrack, subject);
                        }
                        out.items.push_back({item.requestedPath, std::move(item.resolvedTrack), std::move(item.error)});
                    }
                    (*finishHolder)(std::move(out));
                    *pump = {};
                    return;
                }

                auto &item = (*prepared)[index];
                CoreCommand cmd{muzaiten::native::randomUuidV4(), *item.command, {}};
                const auto sent = m_catalogueOwner->submit(m_alive.token(), std::move(cmd),
                    [life, prepared, index, pump](CoreResult<CoreCommandOutcome> outcome) {
                        if (!life) {
                            *pump = {};
                            return;
                        }
                        auto &slot = (*prepared)[index];
                        if (!outcome || !outcome->adHocFile) {
                            slot.error = !outcome
                                ? outcome.error().detail
                                : "Ad-hoc file admission did not return an identity";
                        } else {
                            const auto &admitted = *outcome->adHocFile;
                            Track hydrated = *slot.readTrack;
                            hydrated.missing = false;
                            hydrated.scanError.clear();
                            hydrated.localFile = LocalFileIdentity{
                                admitted.file,
                                admitted.version,
                                admitted.witness,
                                !admitted.managed,
                            };
                            auto &cat = hydrated.localCatalogue.emplace();
                            cat.recording = admitted.recording;
                            cat.canonicalRecording = admitted.canonicalRecording;
                            cat.observedRecording = cat.recording;
                            slot.resolvedTrack = std::move(hydrated);
                        }
                        if (*pump) (*pump)(index + 1, 0);
                    });
                if (!sent) {
                    if (sent.error().code == CoreErrorCode::Busy && busyRetries < 40) {
                        m_loop->scheduleAfter(std::chrono::milliseconds(15), [life, index, busyRetries, pump] {
                            if (!life) {
                                *pump = {};
                                return;
                            }
                            if (*pump) (*pump)(index, busyRetries + 1);
                        });
                        return;
                    }
                    item.error = sent.error().detail;
                    if (*pump) (*pump)(index + 1, 0);
                }
            };
            (*pump)(0, 0);
        });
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
    if (route.status == ServiceRouteResult::Status::Routed && !route.uri.empty()) {
        routed.path = route.uri;
        if (!explicitPublicListing && routed.extensionConnectionId.empty() && !route.connectionId.empty())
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
        std::string canonical = recordingId;
        if (const auto canon = core->canonical(AliasRelation::SameAs, recordingId);
            canon && !canon->canonical.empty()) {
            canonical = canon->canonical;
        }
        LocalCatalogueIdentity identity;
        identity.recording = recordingId;
        identity.observedRecording = recordingId;
        identity.canonicalRecording = canonical;
        m_player->patchExtensionIdentity(*patchOwnerKey, identity, listingId);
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
                if (acctTrack.extensionConnectionId.empty() && !existing.account.empty()
                    && existing.account != "media"
                    && existing.account != ExtensionCatalogue::extensionOwnerAccountToken) {
                    acctTrack.extensionConnectionId = existing.account;
                }
                heldOwnerKey = extensionTrackOwnerKey(acctTrack, routing.get());
            }
        }
        patchHeldIdentity(heldRecordingId, heldListingId, heldOwnerKey);
    } else if (routed.localCatalogue && !routed.localCatalogue->recording.empty()) {
        const std::string &recId = routed.localCatalogue->recording;
        if (const auto found = core->find(recId); found && *found) {
            heldRecordingId = recId;
            heldListingId = routed.extensionListingId;
            patchHeldIdentity(heldRecordingId, heldListingId, heldOwnerKey);
        }
    }

    if (explicitPublicListing && track.hasAccountDisplayMetadata()
        && display.title.empty() && display.artistName.empty() && routed.date.empty()
        && routed.isrc.empty() && display.durationMs <= 0) {
        return;
    }

    auto prepared = m_extensions->prepareExtensionTrackObservation(routed);
    if (!prepared) return;

    const auto *sel = prepared->selection();
    if (!sel) return;
    const bool accountObservation = sel->domainEffectiveScope() == muzaiten::domain::ObservationScope::Account;
    const auto accountAuthorizedFor = [&](const std::string &recordingId) -> bool {
        if (!accountObservation) return true;
        if (recordingId.empty()) return false;
        const auto &subId = sel->domainSubjectIdentity();
        const auto owned = core->accountOwnsSubject(
            subId.extension,
            subId.account,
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
        const auto resolveTarget = [&](const muzaiten::domain::ObservationIdentity &coord) -> std::optional<std::string> {
            if (const auto direct = core->observationIdentity(coord); direct && *direct) return *direct;
            if (coord.scope == muzaiten::domain::ObservationScope::Account) {
                const auto pubCoord = muzaiten::domain::ObservationIdentity::publicCoordinate(
                    coord.service, coord.item, coord.key, coord.recordKind);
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
        const auto subObs = resolveTarget(sel->domainSubjectIdentity());
        std::string subCanon;
        if (subObs && !subObs->empty()) {
            const auto canonSub = core->canonical(AliasRelation::SameAs, *subObs);
            subCanon = (canonSub && !canonSub->canonical.empty()) ? canonSub->canonical : *subObs;
        }
        const bool subjectConflictsWithHeld = !subCanon.empty() && subCanon != heldCanon;
        bool allowed = false;
        if (const auto listId = sel->domainListingIdentity(); listId && !subjectConflictsWithHeld) {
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
            if (const auto listId = sel->domainListingIdentity()) {
                const auto listObs = resolveTarget(*listId);
                if (listObs && !listObs->empty()
                    && (heldListingId.empty() || sameCanonical(*listObs, heldListingId))) {
                    allowed = true;
                }
            } else {
                allowed = true;
            }
        }
        if (!allowed && sel->domainEffectiveScope() == muzaiten::domain::ObservationScope::Public && !subCanon.empty()) {
            allowed = true;
        }
        if (!allowed) return;
    } else if (accountObservation) {
        if (const auto listId = sel->domainListingIdentity()) {
            if (const auto listObs = core->observationIdentity(*listId);
                listObs && *listObs && !(*listObs)->empty()) {
                if (const auto listRec = core->recordingForHeldListing(**listObs);
                    listRec && *listRec && !(*listRec)->empty() && !accountAuthorizedFor(**listRec)) {
                    return;
                }
            }
        }
        if (const auto subObs = core->observationIdentity(sel->domainSubjectIdentity());
            subObs && *subObs && !(*subObs)->empty() && !accountAuthorizedFor(**subObs)) {
            return;
        }
    }

    std::optional<ExtensionTrackOwnerKey> enrichOwner = heldOwnerKey;
    if (sel && ref) {
        const auto domScope = sel->domainEffectiveScope();
        const auto scope = domScope == muzaiten::domain::ObservationScope::Public
            ? ExtensionCatalogue::ObservationScope::Public
            : ExtensionCatalogue::ObservationScope::Account;
        enrichOwner = ExtensionTrackOwnerKey{
            routed.path,
            scope,
            ref->extensionId,
            scope == ExtensionCatalogue::ObservationScope::Public
                ? std::string{}
                : sel->domainSubjectIdentity().account,
        };
    }
    const std::string ownerKeyStr = (enrichOwner && enrichOwner->valid()) ? enrichOwner->cacheKey() : routed.path;
    const std::string key = ownerKeyStr + '|' + display.title
        + '|' + display.artistName + '|' + routed.date + '|'
        + std::to_string(display.durationMs) + '|' + routed.isrc;
    if (m_enrichedExtensionObservationKeys.contains(key)) return;
    if (m_enrichedExtensionObservationKeys.size() >= 2000) {
        m_enrichedExtensionObservationKeys.clear();
    }
    m_enrichedExtensionObservationKeys.insert(key);
    (void)m_catalogueOwner->submit(m_alive.token(), CoreCommand{
        muzaiten::native::randomUuidV4(),
        std::move(*prepared), {}}, {});
}

void AppCore::loadExtensionMetadataCache()
{
    using muzaiten::native::Json;
    namespace nj = muzaiten::native;
    const std::string cacheDir = !m_stores.profile().cache.empty()
        ? m_stores.profile().cache
        : parentDirPath(m_stores.artwork());
    if (cacheDir.empty()) return;
    const auto raw = muzaiten::native::readFile(
        std::filesystem::path(joinPath(cacheDir, "extension-metadata-v1.json")));
    if (!raw) return;
    const auto parsedRoot = nj::parseJsonObject(
        std::string(reinterpret_cast<const char *>(raw->data()), static_cast<std::ptrdiff_t>(raw->size())));
    if (!parsedRoot) return;
    const Json &root = *parsedRoot;
    const int version = nj::getInt(root, "version");
    if (version != 2 && version != 3) return;
    const Json tracksObj = nj::getObjectOrEmpty(root, "tracks");
    for (auto it = tracksObj.begin(); it != tracksObj.end(); ++it) {
        if (!it.value().is_object()) continue;
        const Json &o = it.value();
        CachedExtensionTrackMeta m;
        m.title = nj::getString(o, "title");
        m.artist = nj::getString(o, "artist");
        m.album = nj::getString(o, "album");
        m.date = nj::getString(o, "date");
        m.durationMs = nj::getInt64(o, "durationMs");
        m.trackNumber = nj::getInt(o, "trackNumber");
        m.discNumber = nj::getInt(o, "discNumber");
        m.albumKey = nj::getString(o, "albumKey");
        m.artistKey = nj::getString(o, "artistKey");
        // Version 2 artwork hints lack subject-scoped digest provenance.
        if (version == 3) {
            m.artworkRef = nj::getString(o, "artworkRef");
            m.artworkSha256 = nj::getString(o, "artworkSha256");
            m.artworkWidth = nj::getInt(o, "artworkWidth");
            m.artworkHeight = nj::getInt(o, "artworkHeight");
            m.artworkProvisional = nj::getBool(o, "artworkProvisional", false);
        }
        m.listingId = nj::getString(o, "listingId");
        m.recordingId = nj::getString(o, "recordingId");
        m.releaseId = nj::getString(o, "releaseId");
        m.updatedMs = nj::getInt64(o, "updatedMs");
        m_extensionTrackMetaCache.insert_or_assign(it.key(), std::move(m));
    }
    const Json albumsObj = nj::getObjectOrEmpty(root, "albums");
    for (auto it = albumsObj.begin(); it != albumsObj.end(); ++it) {
        if (!it.value().is_object()) continue;
        const Json &o = it.value();
        CachedExtensionAlbumMeta m;
        m.title = nj::getString(o, "title");
        m.date = nj::getString(o, "date");
        // Version 2 artwork hints lack subject-scoped digest provenance.
        if (version == 3) {
            m.artworkRef = nj::getString(o, "artworkRef");
            m.artworkSha256 = nj::getString(o, "artworkSha256");
            m.artworkWidth = nj::getInt(o, "artworkWidth");
            m.artworkHeight = nj::getInt(o, "artworkHeight");
            m.artworkProvisional = nj::getBool(o, "artworkProvisional", false);
        }
        m.listingId = nj::getString(o, "listingId");
        m.recordingId = nj::getString(o, "recordingId");
        m.releaseId = nj::getString(o, "releaseId");
        m.updatedMs = nj::getInt64(o, "updatedMs");
        m_extensionAlbumMetaCache.insert_or_assign(it.key(), std::move(m));
    }
    m_extensionMetaLastSavedMs = nowEpochMs();
}

void AppCore::saveExtensionMetadataCache(bool force)
{
    // A forced save promises a written file, also for what a running save holds.
    if (force && m_extensionMetaSaver.joinable()) m_extensionMetaSaver.join();
    if (!m_extensionMetaCacheDirty) return;
    const std::int64_t now = nowEpochMs();
    // A save still running leaves the cache dirty, so the next change or the
    // shutdown writes what it missed.
    if (!force && ((now - m_extensionMetaLastSavedMs) < 3000 || m_extensionMetaSaving.load())) return;
    const std::string cacheDir = !m_stores.profile().cache.empty()
        ? m_stores.profile().cache
        : parentDirPath(m_stores.artwork());
    if (cacheDir.empty()) return;
    (void)muzaiten::native::ensureDir(std::filesystem::path(cacheDir));
    m_extensionMetaCacheDirty = false;
    m_extensionMetaLastSavedMs = now;

    const std::string target = joinPath(cacheDir, "extension-metadata-v1.json");
    if (m_extensionMetaSaver.joinable()) m_extensionMetaSaver.join();
    if (force) {
        writeExtensionMetadataCache(target, m_extensionTrackMetaCache, m_extensionAlbumMetaCache);
        return;
    }
    // Thousands of entries take long to encode and to sync to disk.
    m_extensionMetaSaving = true;
    m_extensionMetaSaver = std::jthread([this, target, tracks = m_extensionTrackMetaCache, albums = m_extensionAlbumMetaCache] {
        const auto finished = muzaiten::native::makeScopeGuard([this] { m_extensionMetaSaving = false; });
        try {
            writeExtensionMetadataCache(target, tracks, albums);
        } catch (...) { /* The cache is rebuilt from the services. */ }
    });
}

void AppCore::writeExtensionMetadataCache(const std::string &target,
    const std::unordered_map<std::string, CachedExtensionTrackMeta> &tracks,
    const std::unordered_map<std::string, CachedExtensionAlbumMeta> &albums)
{
    using muzaiten::native::Json;
    Json tracksObj = Json::object();
    for (auto it = tracks.cbegin(); it != tracks.cend(); ++it) {
        const auto &m = it->second;
        Json o = Json::object();
        if (!m.title.empty()) o["title"] = m.title;
        if (!m.artist.empty()) o["artist"] = m.artist;
        if (!m.album.empty()) o["album"] = m.album;
        if (!m.date.empty()) o["date"] = m.date;
        if (m.durationMs > 0) o["durationMs"] = m.durationMs;
        if (m.trackNumber > 0) o["trackNumber"] = m.trackNumber;
        if (m.discNumber > 0) o["discNumber"] = m.discNumber;
        if (!m.albumKey.empty()) o["albumKey"] = m.albumKey;
        if (!m.artistKey.empty()) o["artistKey"] = m.artistKey;
        if (!m.artworkRefDead) {
            if (!m.artworkRef.empty()) o["artworkRef"] = m.artworkRef;
            if (!m.artworkSha256.empty()) o["artworkSha256"] = m.artworkSha256;
            if (m.artworkWidth > 0) o["artworkWidth"] = m.artworkWidth;
            if (m.artworkHeight > 0) o["artworkHeight"] = m.artworkHeight;
            if (m.artworkProvisional) o["artworkProvisional"] = true;
        }
        if (!m.listingId.empty()) o["listingId"] = m.listingId;
        if (!m.recordingId.empty()) o["recordingId"] = m.recordingId;
        if (!m.releaseId.empty()) o["releaseId"] = m.releaseId;
        if (m.updatedMs > 0) o["updatedMs"] = m.updatedMs;
        tracksObj[it->first] = std::move(o);
    }
    Json albumsObj = Json::object();
    for (auto it = albums.cbegin(); it != albums.cend(); ++it) {
        const auto &m = it->second;
        Json o = Json::object();
        if (!m.title.empty()) o["title"] = m.title;
        if (!m.date.empty()) o["date"] = m.date;
        if (!m.artworkRefDead) {
            if (!m.artworkRef.empty()) o["artworkRef"] = m.artworkRef;
            if (!m.artworkSha256.empty()) o["artworkSha256"] = m.artworkSha256;
            if (m.artworkWidth > 0) o["artworkWidth"] = m.artworkWidth;
            if (m.artworkHeight > 0) o["artworkHeight"] = m.artworkHeight;
            if (m.artworkProvisional) o["artworkProvisional"] = true;
        }
        if (!m.listingId.empty()) o["listingId"] = m.listingId;
        if (!m.recordingId.empty()) o["recordingId"] = m.recordingId;
        if (!m.releaseId.empty()) o["releaseId"] = m.releaseId;
        if (m.updatedMs > 0) o["updatedMs"] = m.updatedMs;
        albumsObj[it->first] = std::move(o);
    }
    Json root{
        {"version", 3},
        {"tracks", std::move(tracksObj)},
        {"albums", std::move(albumsObj)},
    };

    (void)muzaiten::native::atomicWriteFile(
        std::filesystem::path(target),
        muzaiten::native::dumpJsonSafe(root),
        0600);
}

std::optional<AppCore::CachedArtworkHint> AppCore::lookupCachedExtensionArtwork(
    const std::string &mediaUri, const std::string &connectionId, bool *blockedByPinOut) const
{
    if (blockedByPinOut) *blockedByPinOut = false;
    const auto ref = MediaRef::fromUri(mediaUri);
    if (!ref) return std::nullopt;
    const std::string extId = ref->extensionId;
    const std::string uri = ref->toUri();
    const auto routing = serviceRouting();
    const auto lookup = [&](const std::string &pin) -> std::optional<CachedArtworkHint> {
        const auto keys = artworkOwners(uri, extId, pin, routing.get());
        std::optional<CachedArtworkHint> best;
        std::int64_t newest = -1;
        for (const auto &owner : keys) {
            const auto it = m_extensionTrackMetaCache.find(owner.cacheKey());
            if (it == m_extensionTrackMetaCache.cend()) continue;
            const auto &meta = it->second;
            const auto consider = [&](const auto &art) {
                if (art.artworkRefDead || art.artworkRef.empty()) return;
                if (best && (best->provisional == art.artworkProvisional
                              ? art.updatedMs <= newest : art.artworkProvisional)) return;
                best = CachedArtworkHint{art.artworkRef, art.artworkSha256, extId, owner.account,
                    meta.listingId, meta.recordingId, meta.releaseId, owner.isPublic(),
                    art.artworkProvisional, art.artworkWidth, art.artworkHeight, meta.albumKey};
                newest = art.updatedMs;
            };
            if (!meta.artworkRef.empty()) {
                consider(meta);
            } else if (!meta.albumKey.empty()) {
                const auto album = m_extensionAlbumMetaCache.find(
                    extensionAlbumCacheKey(owner, meta.albumKey));
                if (album != m_extensionAlbumMetaCache.cend()) consider(album->second);
            }
        }
        return best;
    };
    if (!connectionId.empty()) {
        if (auto hint = lookup(connectionId)) return hint;
    }
    if (auto hint = lookup({})) return hint;

    if (blockedByPinOut != nullptr) {
        const std::string acctPrefix = "ext-owner|1|" + extId + '|';
        const std::string uriSuffix = '|' + uri;
        for (auto it = m_extensionTrackMetaCache.cbegin(); it != m_extensionTrackMetaCache.cend(); ++it) {
            if (!it->first.starts_with(acctPrefix) || !it->first.ends_with(uriSuffix)) continue;
            if (!it->second.artworkRefDead && !it->second.artworkRef.empty()) {
                *blockedByPinOut = true;
                break;
            }
        }
    }
    return std::nullopt;
}

std::optional<AppCore::CachedCoreIds> AppCore::lookupCachedExtensionCoreIds(
    const std::string &mediaUri, const std::string &connectionId) const
{
    if (mediaUri.empty()) return std::nullopt;
    const auto ref = MediaRef::fromUri(mediaUri);
    if (!ref || ref->extensionId.empty() || ref->item.empty()) return std::nullopt;

    const std::string extId = ref->extensionId;
    const std::string uri = ref->toUri();
    const std::string trimmedConn = muzaiten::native::trimUnicode(connectionId);
    std::string normalizedConn = trimmedConn;
    if (!trimmedConn.empty()) {
        if (const auto routing = serviceRouting()) {
            if (const auto active = routing->connectionForAccountPin(ref->extensionId, trimmedConn);
                active && !active->empty()) {
                normalizedConn = *active;
            }
        }
    }

    CachedCoreIds out;
    const auto mergeFrom = [&](const CachedExtensionTrackMeta &m) {
        if (out.listingId.empty() && !m.listingId.empty()) out.listingId = m.listingId;
        if (out.recordingId.empty() && !m.recordingId.empty()) out.recordingId = m.recordingId;
        if (out.releaseId.empty() && !m.releaseId.empty()) out.releaseId = m.releaseId;
    };

    if (!trimmedConn.empty()) {
        const std::vector<std::string> candidates = (normalizedConn != trimmedConn)
            ? std::vector<std::string>{normalizedConn, trimmedConn}
            : std::vector<std::string>{normalizedConn};
        for (const std::string &acct : candidates) {
            const std::string acctKey = "ext-owner|1|" + extId + '|'
                + acct + '|' + uri;
            if (const auto it = m_extensionTrackMetaCache.find(acctKey);
                it != m_extensionTrackMetaCache.cend()) {
                mergeFrom(it->second);
            }
        }
    }

    const std::string pubKey = "ext-owner|0|" + extId + "||" + uri;
    if (const auto it = m_extensionTrackMetaCache.find(pubKey);
        it != m_extensionTrackMetaCache.cend()) {
        mergeFrom(it->second);
    }

    if (out.empty()) return std::nullopt;
    return out;
}

void AppCore::rememberExtensionTrackMetadata(const Track &rawTrack, bool fresherLive)
{
    if (!rawTrack.hasServiceSource()) return;
    std::vector<Track> batch;
    batch.push_back(rawTrack);
    rememberExtensionTrackMetadata(batch, nullptr, /*patchLiveQueue=*/false, fresherLive);
}

void AppCore::rememberExtensionTrackMetadata(const std::vector<Track> &tracks,
                                             muzaiten::domain::CoreStore *openedCore,
                                             bool patchLiveQueue,
                                             bool fresherLive)
{
    if (tracks.empty()) return;
    const auto routing = serviceRouting();
    const auto publicLookup = m_extensions ? m_extensions->publicMetadataCacheLookup() : PublicMetadataCacheLookup{};
    const std::int64_t now = nowEpochMs();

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
        const std::string cacheKey = ownerKey->cacheKey();
        auto &entry = m_extensionTrackMetaCache[cacheKey];
        bool changed = false;
        const auto takeStr = [&](std::string &dst, const std::string &src) {
            if (!src.empty() && dst != src && (dst.empty() || src.size() > dst.size())) {
                dst = src;
                changed = true;
            }
        };
        if (entry.title.empty() && !display.title.empty()) { entry.title = display.title; changed = true; }
        if (entry.artist.empty() && !display.artistName.empty()) { entry.artist = display.artistName; changed = true; }
        if (entry.album.empty() && !display.albumTitle.empty()) { entry.album = display.albumTitle; changed = true; }
        const std::string trackDateTrim = muzaiten::native::trimUnicode(track.date);
        takeStr(entry.date, trackDateTrim);
        if (entry.durationMs <= 0 && display.durationMs > 0) { entry.durationMs = display.durationMs; changed = true; }
        if (entry.trackNumber <= 0 && track.trackNumber > 0) { entry.trackNumber = track.trackNumber; changed = true; }
        if (entry.discNumber <= 0 && track.discNumber > 0) { entry.discNumber = track.discNumber; changed = true; }
        if (entry.albumKey.empty() && !track.extensionAlbumKey.empty()) { entry.albumKey = track.extensionAlbumKey; changed = true; }
        if (entry.artistKey.empty() && !track.extensionArtistKey.empty()) { entry.artistKey = track.extensionArtistKey; changed = true; }
        if (entry.listingId.empty() && !track.extensionListingId.empty()) { entry.listingId = track.extensionListingId; changed = true; }
        if (track.localCatalogue) {
            const std::string &recId = !track.localCatalogue->canonicalRecording.empty()
                ? track.localCatalogue->canonicalRecording
                : track.localCatalogue->recording;
            if (entry.recordingId.empty() && !recId.empty()) { entry.recordingId = recId; changed = true; }
            if (entry.releaseId.empty() && !track.localCatalogue->release.empty()) {
                entry.releaseId = track.localCatalogue->release;
                changed = true;
            }
        }
        const bool artworkOwnerKnown = ownerKey->isPublic() || !track.extensionConnectionId.empty()
            || (track.extensionListing && track.extensionListing->accountScoped)
            || ownerKey->account == ExtensionCatalogue::extensionOwnerAccountToken;
        if (artworkOwnerKnown && track.path == ownerKey->uri && !track.extensionArtworkPublicFallback
            && (entry.albumKey.empty() || track.extensionAlbumKey.empty() || entry.albumKey == track.extensionAlbumKey)
            && applyExtensionArtworkReplacementQt(
                entry.artworkRef, entry.artworkSha256, entry.artworkWidth, entry.artworkHeight,
                entry.artworkProvisional, entry.artworkRefDead,
                track.extensionArtworkRef, track.extensionArtworkSha256,
                track.extensionArtworkWidth, track.extensionArtworkHeight,
                track.extensionArtworkProvisional, track.extensionArtworkRefDead, fresherLive)) {
            changed = true;
        }
        if (ownerKey->isPublic() && m_extensions && (!entry.title.empty() || entry.durationMs > 0)) {
            m_extensions->notePublicTrackMetadata(cacheKey, entry.title, entry.durationMs);
        }
        if (changed) {
            entry.updatedMs = now;
            if (m_runtimeIpcV2 && (!entry.listingId.empty() || !entry.recordingId.empty() || !entry.releaseId.empty()))
                m_runtimeIpcV2->notifyExtensionArtworkBound(
                    ownerKey->uri, ownerKey->account);
            anyTrackChanged = true;
        }
        if (!track.extensionAlbumKey.empty()) {
            const std::string albCacheKey = extensionAlbumCacheKey(*ownerKey, track.extensionAlbumKey);
            auto &alb = m_extensionAlbumMetaCache[albCacheKey];
            bool albChanged = false;
            if (alb.title.empty() && !display.albumTitle.empty()) { alb.title = display.albumTitle; albChanged = true; }
            if (!trackDateTrim.empty()
                && (alb.date.empty() || trackDateTrim.size() > alb.date.size())) {
                alb.date = trackDateTrim;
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
            std::vector<std::pair<std::int64_t, std::string>> ages;
            ages.reserve(m_extensionTrackMetaCache.size());
            for (auto it = m_extensionTrackMetaCache.cbegin(); it != m_extensionTrackMetaCache.cend(); ++it) {
                ages.push_back({it->second.updatedMs, it->first});
            }
            std::sort(ages.begin(), ages.end());
            const int drop = static_cast<int>(m_extensionTrackMetaCache.size()) - 9000;
            for (int i = 0; i < drop && i < static_cast<int>(ages.size()); ++i) {
                m_extensionTrackMetaCache.erase(ages.at(i).second);
            }
        }
    }
    if (anyAlbumChanged) {
        m_extensionMetaCacheDirty = true;
        if (m_extensionAlbumMetaCache.size() > 4000) {
            std::vector<std::pair<std::int64_t, std::string>> ages;
            ages.reserve(m_extensionAlbumMetaCache.size());
            for (auto it = m_extensionAlbumMetaCache.cbegin(); it != m_extensionAlbumMetaCache.cend(); ++it) {
                ages.push_back({it->second.updatedMs, it->first});
            }
            std::sort(ages.begin(), ages.end());
            const int drop = static_cast<int>(m_extensionAlbumMetaCache.size()) - 3000;
            for (int i = 0; i < drop && i < static_cast<int>(ages.size()); ++i) {
                m_extensionAlbumMetaCache.erase(ages.at(i).second);
            }
        }
    }
    if (anyTrackChanged || anyAlbumChanged) {
        saveExtensionMetadataCache(false);
    }
    if (patchLiveQueue && m_player) {
        if (m_player->mergeExtensionTrackMetadata(std::vector<Track>(tracks.cbegin(), tracks.cend()), fresherLive)
            && m_queueSession) {
            m_queueSession->scheduleQueueStateSave();
        }
    }
}

void AppCore::rememberExtensionArtworkSha256(const std::string &subjectUri, const std::string &extensionId,
                                             const std::string &connectionId, const std::string &artworkRef,
                                             const std::string &sha256Hex)
{
    const auto isLowerHex = [](std::string_view s) {
        return std::ranges::all_of(s, [](char ch) {
            return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        });
    };
    if (artworkRef.empty() || sha256Hex.size() != 64 || !isLowerHex(sha256Hex)) return;
    updateExtensionArtwork(subjectUri, extensionId, connectionId,
                           {ExtensionArtworkUpdate::Kind::Digest, artworkRef, {}, sha256Hex});
}

void AppCore::markExtensionTrackArtworkRefDead(const std::string &subjectUri, const std::string &extensionId,
                                               const std::string &connectionId, const std::string &deadRef)
{
    if (deadRef.empty()) return;
    updateExtensionArtwork(subjectUri, extensionId, connectionId,
                           {ExtensionArtworkUpdate::Kind::Dead, deadRef, {}, {}});
}

void AppCore::healExtensionTrackArtworkRef(const std::string &subjectUri, const std::string &extensionId,
                                           const std::string &connectionId, const std::string &newRef,
                                           const std::string &newSha256Hex, bool newProvisional,
                                           const std::string &requestedRef, bool publicScope)
{
    if (newRef.empty() || (!publicScope && connectionId.empty())) return;
    updateExtensionArtwork(subjectUri, extensionId, publicScope ? std::string{} : connectionId,
                           {ExtensionArtworkUpdate::Kind::Heal, requestedRef,
                            newRef, newSha256Hex, newProvisional});
}

void AppCore::updateExtensionArtwork(const std::string &subjectUri, const std::string &extensionId,
                                     const std::string &connectionId, ExtensionArtworkUpdate update)
{
    const auto routing = serviceRouting();
    const auto keys = artworkOwners(subjectUri, extensionId, connectionId, routing.get());
    if (keys.empty()) return;
    const auto &owner = keys.front();
    if (!owner.isPublic() && routing) {
        const auto ext = routing->extension(extensionId);
        if (ext && ext->hasAccountConnections()
            && !routing->connectionForAccountPin(extensionId, connectionId)) return;
    }

    const auto current = lookupCachedExtensionArtwork(subjectUri, connectionId);
    if (current && current->isPublic == owner.isPublic()) {
        const std::string curRef = current->artworkRef;
        if (curRef != update.requestedRef
            && (!update.requestedRef.empty() || curRef != update.resolvedRef)) return;
        if (update.provisional && !current->provisional) return;
        if (update.kind == ExtensionArtworkUpdate::Kind::Digest && !current->artworkSha256.empty()
            && current->artworkSha256 != update.sha256) return;
        update.albumKey = current->albumKey;
    }
    bool changed = false;
    const std::int64_t now = nowEpochMs();
    for (const auto &key : keys) {
        const std::string cacheKeyQ = key.cacheKey();
        auto it = m_extensionTrackMetaCache.find(cacheKeyQ);
        if (it == m_extensionTrackMetaCache.end()) {
            if (key != owner || update.kind != ExtensionArtworkUpdate::Kind::Heal) continue;
            CachedExtensionTrackMeta entry;
            entry.albumKey = update.albumKey;
            it = m_extensionTrackMetaCache.emplace(cacheKeyQ, std::move(entry)).first;
        }
        auto &meta = it->second;
        if (!update.albumKey.empty() && !meta.albumKey.empty() && update.albumKey != meta.albumKey) continue;
        std::string ref = meta.artworkRef;
        std::string sha = meta.artworkSha256;
        if (update.apply(ref, sha, meta.artworkWidth, meta.artworkHeight,
                         meta.artworkProvisional, meta.artworkRefDead)) {
            meta.artworkRef = ref;
            meta.artworkSha256 = sha;
            meta.updatedMs = now;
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
        if (it->second.artworkRefDead) {
            it->second.artworkRefDead = false;
            changed = true;
        }
        if (!it->second.artworkSha256.empty()) {
            it->second.artworkSha256.clear();
            changed = true;
        }
    }
    for (auto it = m_extensionAlbumMetaCache.begin(); it != m_extensionAlbumMetaCache.end(); ++it) {
        if (it->second.artworkRefDead) {
            it->second.artworkRefDead = false;
            changed = true;
        }
        if (!it->second.artworkSha256.empty()) {
            it->second.artworkSha256.clear();
            changed = true;
        }
    }
    if (changed) {
        m_extensionMetaCacheDirty = true;
        saveExtensionMetadataCache(false);
    }
}

void AppCore::hydrateExtensionTracks(std::vector<Track> &tracks, bool fresherLive, bool patchLiveQueue,
                                     std::shared_ptr<const ServiceRoutingTable> routingOverride,
                                     bool allowCoreOpen)
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;
    if (tracks.empty()) return;
    const bool hasAnyExtension = std::ranges::any_of(tracks, [](const Track &track) {
        return track.hasServiceSource() || !track.extensionListingId.empty();
    });
    if (!hasAnyExtension) return;

    const auto routing = routingOverride ? std::move(routingOverride) : serviceRouting();
    std::optional<CoreStore> core;
    if (allowCoreOpen && m_selectedHistory) {
        if (auto opened = CoreStore::open(m_selectedHistory->corePath())) core.emplace(std::move(*opened));
    }

    if (allowCoreOpen) {
        for (Track &track : tracks) {
            if (!track.hasServiceSource() && track.extensionListingId.empty()) continue;
            if (core) QueueSession::hydrateListingIdentity(*core, *routing, track);
        }
        rememberExtensionTrackMetadata(tracks, core ? &*core : nullptr, /*patchLiveQueue=*/false, fresherLive);
    }

    for (Track &track : tracks) {
        if (!track.hasServiceSource() && track.extensionListingId.empty()) continue;
        const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
        const auto ownerKey = extensionTrackOwnerKey(track, routing.get(), &route);
        if (!ownerKey || !ownerKey->valid()) continue;
        if (const auto it = m_extensionTrackMetaCache.find(ownerKey->cacheKey());
            it != m_extensionTrackMetaCache.cend()) {
            const auto &m = it->second;
            if ((track.title.empty() || (track.extensionAccountDisplayMask & Track::AccountDisplayTitle))
                && !m.title.empty()) {
                track.title = m.title;
                track.clearAccountDisplayField(Track::AccountDisplayTitle);
            }
            if (track.artistName.empty() && !m.artist.empty()) track.artistName = m.artist;
            if (track.albumTitle.empty() && !m.album.empty()) track.albumTitle = m.album;
            const std::string mDate = m.date;
            if (!mDate.empty() && (track.date.empty() || mDate.size() > track.date.size())) track.date = mDate;
            if ((track.durationMs <= 0 || (track.extensionAccountDisplayMask & Track::AccountDisplayDuration))
                && m.durationMs > 0) {
                track.durationMs = m.durationMs;
                track.clearAccountDisplayField(Track::AccountDisplayDuration);
            }
            if (track.trackNumber <= 0 && m.trackNumber > 0) track.trackNumber = m.trackNumber;
            if (track.discNumber <= 0 && m.discNumber > 0) track.discNumber = m.discNumber;
            if (track.extensionAlbumKey.empty() && !m.albumKey.empty()) track.extensionAlbumKey = m.albumKey;
            if (track.extensionArtistKey.empty() && !m.artistKey.empty()) track.extensionArtistKey = m.artistKey;
            if (track.extensionListingId.empty() && !m.listingId.empty()) track.extensionListingId = m.listingId;
        }
        if (!track.extensionAlbumKey.empty()) {
            const std::string albKey = extensionAlbumCacheKey(*ownerKey, track.extensionAlbumKey);
            if (const auto ait = m_extensionAlbumMetaCache.find(albKey); ait != m_extensionAlbumMetaCache.cend()) {
                const std::string aDate = ait->second.date;
                if (!aDate.empty() && (track.date.empty() || aDate.size() > track.date.size())) track.date = aDate;
            }
        }
        if (track.path != ownerKey->uri) continue;
        const auto hint = lookupCachedExtensionArtwork(track.path,
            !track.extensionListing && track.extensionConnectionId.empty()
                ? std::string{} : ownerKey->account);
        if (hint && (track.extensionAlbumKey.empty() || hint->albumKey.empty()
                     || track.extensionAlbumKey == hint->albumKey)) {
            mergeExtensionArtwork(track, hint->artworkRef, hint->artworkSha256,
                                  hint->width, hint->height,
                                  hint->provisional, false, hint->isPublic && !ownerKey->isPublic(), !fresherLive);
            if (track.extensionListingId.empty() && !hint->listingId.empty()) {
                track.extensionListingId = hint->listingId;
            }
        }
    }
    const auto patchLiveQueueOnce = muzaiten::native::makeScopeGuard([this, &tracks, fresherLive, patchLiveQueue]() {
        if (patchLiveQueue && m_player && !tracks.empty()) {
            if (m_player->mergeExtensionTrackMetadata(std::vector<Track>(tracks.cbegin(), tracks.cend()), fresherLive)
                && m_queueSession) {
                m_queueSession->scheduleQueueStateSave();
            }
        }
    });
    if (!core) return;
    const auto install = core->installation();
    if (!install || install->listener.empty()) return;
    const auto sourceIndex = m_catalogueOwner ? m_catalogueOwner->sourceIndex() : nullptr;

    std::vector<std::string> subjects;
    std::unordered_map<std::string, std::vector<std::ptrdiff_t>> subjectRows;
    for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(tracks.size()); ++i) {
        Track &track = tracks[i];
        if (!track.hasServiceSource() && track.extensionListingId.empty()) continue;
        std::optional<MediaRef> ref;
        if (const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
            route.status == ServiceRouteResult::Status::Routed) {
            ref = MediaRef::fromUri(route.uri);
        }
        if (!ref) ref = MediaRef::fromUri(track.path);
        std::string canonical;
        if (track.localCatalogue && !track.localCatalogue->canonicalRecording.empty()) {
            canonical = track.localCatalogue->canonicalRecording;
        } else if (track.localCatalogue && !track.localCatalogue->recording.empty()) {
            const std::string &raw = track.localCatalogue->recording;
            if (const auto grp = core->canonical(AliasRelation::SameAs, raw); grp && !grp->canonical.empty()) {
                canonical = grp->canonical;
            } else {
                canonical = raw;
            }
            track.localCatalogue->canonicalRecording = canonical;
        } else if (ref || !track.extensionListingId.empty()) {
            const auto match = resolveExtensionObservation(*core, *routing, track);
            if (match.found()) {
                auto &id = track.localCatalogue.emplace();
                id.recording = match.recordingId;
                id.observedRecording = id.recording;
                if (const auto grp = core->canonical(AliasRelation::SameAs, match.recordingId); grp && !grp->canonical.empty()) {
                    canonical = grp->canonical;
                } else {
                    canonical = match.recordingId;
                }
                id.canonicalRecording = canonical;
                if (track.extensionListingId.empty() && !match.listingId.empty()) {
                    track.extensionListingId = match.listingId;
                }
            }
        }
        QueueSession::hydrateListingIdentity(*core, *routing, track);
        if (!track.extensionListing && track.extensionConnectionId.empty() && sourceIndex && !canonical.empty() && ref) {
            const auto services = routing->declaredServices(ref->extensionId);
            if (const auto group = sourceIndex->find(canonical)) {
                for (const auto &src : group->sources) {
                    const auto *addr = std::get_if<ListingSourceAddress>(&src.address);
                    if (!addr || addr->accountScoped) continue;
                    if (addr->key == ref->item && std::ranges::contains(services, addr->service)) {
                        track.extensionListing = TrackListingIdentity{
                            .service = addr->service,
                            .key = addr->key,
                            .ownerExtension = {},
                            .ownerAccount = {},
                            .instance = {},
                            .accountScoped = false,
                        };
                        if (track.extensionListingId.empty())
                            track.extensionListingId = src.accepted.id;
                        track.extensionConnectionId.clear();
                        break;
                    }
                }
            }
        }
        if (canonical.empty()) continue;
        const std::string key = canonical;
        auto &rows = subjectRows[key];
        if (rows.empty()) subjects.push_back(canonical);
        rows.push_back(i);
    }
    if (subjects.empty()) return;

    const auto ratings = core->activeRatings(install->listener, subjects);
    if (ratings && ratings->size() == subjects.size()) {
        for (std::size_t s = 0; s < subjects.size(); ++s) {
            const auto &rating = ratings->at(s);
            const std::vector<std::ptrdiff_t> rows = mapValue(subjectRows, subjects[s]);
            for (const std::ptrdiff_t row : rows) {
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
            const std::vector<std::ptrdiff_t> rows = mapValue(subjectRows, subjects[s]);
            for (const std::ptrdiff_t row : rows) {
                LocalCatalogue::applyActivePreference(tracks[row], pref);
            }
        }
    }
}

void AppCore::rehydrateLiveQueueExtensionTracks(std::shared_ptr<const ServiceRoutingTable> routingOverride)
{
    if (m_shutdownStarted || !m_player) return;
    std::vector<Track> extTracks;
    std::unordered_set<std::string> seenOccurrences;
    const auto &queue = m_player->queue();
    extTracks.reserve(static_cast<std::ptrdiff_t>(queue.size()));
    for (const Track &track : queue) {
        if (!track.hasServiceSource() && track.extensionListingId.empty()) continue;
        extTracks.push_back(track);
        if (!track.queueOccurrenceId.empty()) seenOccurrences.insert(track.queueOccurrenceId);
    }
    const Track &current = m_player->currentTrack();
    if ((current.hasServiceSource() || !current.extensionListingId.empty())
        && !current.queueOccurrenceId.empty()
        && !seenOccurrences.contains(current.queueOccurrenceId)) {
        extTracks.push_back(current);
    }
    if (extTracks.empty()) return;
    hydrateExtensionTracks(extTracks, /*fresherLive=*/false, /*patchLiveQueue=*/false, std::move(routingOverride));
    if (m_player->patchHydratedExtensionQueueRows(std::vector<Track>(extTracks.cbegin(), extTracks.cend()))
        && m_queueSession) {
        m_queueSession->scheduleQueueStateSave();
    }
}

void AppCore::scheduleExtensionQueueBackfill(int delayMs)
{
    if (m_shutdownStarted || !m_extensions || !m_player || m_extensionBackfillScheduled) return;
    m_extensionBackfillScheduled = true;
    m_loop->scheduleAfter(std::chrono::milliseconds(std::max(0, delayMs)), [this, alive = m_alive.token()]() {
        if (!alive) return;
        m_extensionBackfillScheduled = false;
        pumpExtensionQueueBackfill();
    });
}

void AppCore::pumpExtensionQueueBackfill()
{
    using namespace ExtensionCatalogue;
    if (m_shutdownStarted || !m_extensions || !m_player || m_extensionBackfillInFlight) return;
    const std::uint64_t rev = m_player->queueRevision();
    if (rev != m_extensionBackfillQueueRev) {
        m_extensionBackfillQueueRev = rev;
        m_extensionBackfillRequestsThisRev = 0;
    }
    if (m_extensionBackfillRequestsThisRev >= 30) return;

    const auto statuses = m_extensions->extensions();
    std::unordered_map<std::string, ExtensionConnectionRef> readyConnections;
    std::unordered_set<std::string> pausedForPlayback;
    for (const auto &ext : statuses) {
        if (ext.state != ExtensionStatus::State::Ready || !(std::ranges::find(ext.granted, ExtensionCatalogue::capability) != ext.granted.end())) {
            continue;
        }
        if (m_extensions->hasForegroundMediaResolve(ext.id)) {
            pausedForPlayback.insert(ext.id);
            continue;
        }
        for (const auto &conn : ext.connections) {
            if (conn.connected && !conn.retired) {
                readyConnections.insert_or_assign(ext.id, conn.ref);
                break;
            }
        }
    }
    for (const std::string &pausedExtId : pausedForPlayback) {
        m_extensions->registerForegroundResolveIdleWake(
            pausedExtId, static_cast<const void *>(&m_extensionBackfillOwner), m_alive.token(),
            [this]() {
                if (!m_shutdownStarted) pumpExtensionQueueBackfill();
            });
    }
    if (readyConnections.empty()) return;

    const auto routing = m_extensions->serviceRouting();
    const auto &queue = m_player->queue();
    std::optional<PendingBackfillJob> chosen;
    for (const Track &t : queue) {
        if (!t.hasServiceSource()) continue;
        const bool needsDate = muzaiten::native::trimUnicode(t.date).empty();
        const bool needsArt = muzaiten::native::trimUnicode(t.extensionArtworkRef).empty() || t.extensionArtworkRefDead;
        const bool needsArtist = muzaiten::native::trimUnicode(t.artistName).empty();
        if (!needsDate && !needsArt && !needsArtist) continue;
        const auto route = routing->routeTrack(t, ServiceRoutingTable::TrackUse::ExtensionAction);
        if (route.status != ServiceRouteResult::Status::Routed) continue;
        const auto ref = MediaRef::fromUri(route.uri);
        if (!ref || ref->extensionId.empty() || ref->item.empty()) continue;
        const std::string refExtQ = ref->extensionId;
        const auto readyIt = readyConnections.find(refExtQ);
        if (readyIt == readyConnections.cend()) continue;
        const std::string &activeConnId = readyIt->second.id;
        const bool publicListing = t.extensionListing && !t.extensionListing->accountScoped;
        if (!publicListing && route.connectionId != activeConnId) continue;
        const auto ownerKey = extensionTrackOwnerKey(t, routing.get(), &route);
        if (!ownerKey || !ownerKey->valid()) continue;

        const std::string primary = routing ? routing->primaryService(ref->extensionId) : std::string{};
        const std::string service = primary.empty() ? ref->extensionId : primary;
        if (!t.extensionAlbumKey.empty()) {
            const std::string attemptKey = "alb|"
                + extensionAlbumCacheKey(*ownerKey, t.extensionAlbumKey);
            if (!m_extensionBackfillAttempted.contains(attemptKey)
                && !m_extensionBackfillInFlightKeys.contains(attemptKey)) {
                chosen = PendingBackfillJob{refExtQ, activeConnId, service,
                    t.extensionAlbumKey, {}, route.uri, attemptKey};
                break;
            }
        }
        if (!chosen) {
            const std::string attemptKey = "rec|" + ownerKey->cacheKey();
            if (!m_extensionBackfillAttempted.contains(attemptKey)
                && !m_extensionBackfillInFlightKeys.contains(attemptKey)) {
                chosen = PendingBackfillJob{refExtQ, activeConnId, service, {},
                    ref->item, route.uri, attemptKey};
            }
        }
    }
    if (!chosen) {
        return;
    }
    std::vector<std::string> attemptKeys;
    if (!chosen->attemptKey.empty()) {
        attemptKeys.push_back(chosen->attemptKey);
    }

    const auto connIt = readyConnections.find(chosen->extensionId);
    if (connIt == readyConnections.cend()) return;

    m_extensionBackfillInFlight = true;
    for (const std::string &key : attemptKeys) {
        m_extensionBackfillInFlightKeys.insert(key);
    }
    ++m_extensionBackfillRequestsThisRev;

    const bool isRelease = !chosen->albumKey.empty();
    Reference queryRef;
    SubjectKind queryKind = SubjectKind::Recording;
    const std::string chosenExtStd = chosen->extensionId;
    if (isRelease) {
        const auto relDecl = routing ? routing->serviceItem(chosenExtStd, "release") : std::nullopt;
        queryRef = relDecl
            ? Reference{relDecl->service, relDecl->item, chosen->albumKey}
            : Reference{chosen->service, "release", chosen->albumKey};
        queryKind = SubjectKind::Release;
    } else {
        const auto playDecl = routing ? routing->playableServiceItem(chosenExtStd) : std::nullopt;
        queryRef = playDecl
            ? Reference{playDecl->service, playDecl->item, chosen->itemKey}
            : Reference{chosen->service, "recording", chosen->itemKey};
        queryKind = (playDecl && playDecl->subjectKind == "track")
            ? SubjectKind::Track
            : SubjectKind::Recording;
    }
    const std::string extId = chosen->extensionId;
    const std::string connId = connIt->second.id;
    const auto alive = m_alive.token();

    m_extensions->requestCatalogue(m_extensionBackfillOwner, extId, connIt->second,
        Detail{queryRef, queryKind, {}, isRelease ? 200 : 1},
        [this, alive, extId, connId, attemptKeys, queryRef, isRelease](Async::Result<ExtensionCatalogue::Result> reply) {
            if (!alive || m_shutdownStarted) return;
            AppCore *guard = this;
            guard->m_extensionBackfillInFlight = false;
            for (const std::string &key : attemptKeys) {
                guard->m_extensionBackfillInFlightKeys.erase(key);
            }
            const auto replyRouting = guard->serviceRouting();
            const std::string extIdStd = extId;
            const std::string connIdStd = connId;
            const bool succeeded = reply.ok() && reply.value
                && replyRouting->connectionForAccountPin(extIdStd, connIdStd) == connIdStd;
            if (succeeded) {
                for (const std::string &key : attemptKeys) {
                    guard->m_extensionBackfillAttempted.insert(key);
                    guard->m_extensionBackfillFailCounts.erase(key);
                }
                if (guard->m_extensionBackfillAttempted.size() > 8000) {
                    guard->m_extensionBackfillAttempted.clear();
                }
                const auto &res = *reply.value;
                const std::vector<std::string> replyServices = replyRouting->declaredServices(extIdStd);
                bool releasePublic = false;
                std::string releaseDate;
                std::string releaseTitle;
                std::string releaseKey;
                std::optional<ExtensionCatalogue::Artwork> releaseArt;
                if (const auto *root = std::get_if<ExtensionCatalogue::Item>(&res.content)) {
                    if (isRelease && root->kind == SubjectKind::Release && root->source.ref == queryRef) {
                        releasePublic = isEffectivePublicCatalogueSource(*replyRouting, extIdStd, root->source)
                            && isPublicCatalogueSubject(replyServices, *root);
                        releaseKey = root->source.ref.key;
                        if (const auto *t = std::get_if<std::string>(&root->fields.title)) releaseTitle = *t;
                        if (const auto *r = std::get_if<std::string>(&root->fields.released)) releaseDate = *r;
                        releaseArt = root->artwork;
                        if (releaseArt && !releaseKey.empty()) {
                            const ExtensionTrackOwnerKey owner{{}, releasePublic ? ObservationScope::Public : ObservationScope::Account,
                                                               extIdStd, releasePublic ? std::string{} : connIdStd};
                            auto &album = guard->m_extensionAlbumMetaCache[
                                extensionAlbumCacheKey(owner, releaseKey)];
                            const std::string artSha = releaseArt->sha256 ? muzaiten::native::toHex(*releaseArt->sha256) : std::string{};
                            if (applyExtensionArtworkReplacementQt(
                                    album.artworkRef, album.artworkSha256, album.artworkWidth, album.artworkHeight,
                                    album.artworkProvisional, album.artworkRefDead, releaseArt->ref,
                                    artSha,
                                    releaseArt->width.value_or(0), releaseArt->height.value_or(0),
                                    releaseArt->provisional, false, true)) {
                                album.updatedMs = nowEpochMs();
                                guard->m_extensionMetaCacheDirty = true;
                            }
                        }
                    }
                }
                std::unordered_map<ExtensionTrackOwnerKey, Track> updatesByKey;
                const std::string releaseKeyStd = releaseKey;
                const std::string releaseTitleStd = releaseTitle;
                const std::string releaseDateStd = releaseDate;
                const auto collectItem = [&](const ExtensionCatalogue::Item &item) {
                    auto projected = projectTrackFromItem(extId, connId, replyRouting.get(), item, false);
                    if (!projected) return;
                    Track t = std::move(*projected);
                    const bool itemPublic = t.extensionListing && !t.extensionListing->accountScoped;
                    const bool allowReleaseFallback = (!itemPublic || releasePublic) && !releaseKeyStd.empty()
                        && (t.extensionAlbumKey.empty() || t.extensionAlbumKey == releaseKeyStd);
                    if (allowReleaseFallback && t.albumTitle.empty() && !releaseTitleStd.empty()) t.albumTitle = releaseTitleStd;
                    if (allowReleaseFallback && t.extensionAlbumKey.empty() && !releaseKeyStd.empty()) t.extensionAlbumKey = releaseKeyStd;
                    if (allowReleaseFallback && t.date.empty() && !releaseDateStd.empty()) t.date = releaseDateStd;
                    if (allowReleaseFallback && releaseArt)
                        applyReleaseArtwork(t, releaseKeyStd, releasePublic, *releaseArt);
                    guard->rememberExtensionTrackMetadata(t);
                    if (const auto itemOwner = extensionTrackOwnerKey(t, replyRouting.get()); itemOwner && itemOwner->valid()) {
                        updatesByKey[*itemOwner] = std::move(t);
                    }
                };
                if (const auto *root = std::get_if<ExtensionCatalogue::Item>(&res.content)) {
                    collectItem(*root);
                }
                for (const auto &child : res.detailItems) {
                    collectItem(child);
                }
                std::vector<Track> updates;
                updates.reserve(updatesByKey.size());
                for (auto &[_, track] : updatesByKey) {
                    updates.push_back(std::move(track));
                }
                if (!updates.empty() && guard->m_player && guard->m_player->mergeExtensionTrackMetadata(updates)) {
                    for (const Track &u : updates) {
                        guard->enrichExtensionTrackObservation(u);
                    }
                    if (guard->m_queueSession) {
                        guard->m_queueSession->scheduleQueueStateSave();
                    }
                }
            } else if (reply.status != Async::Status::Canceled) {
                for (const std::string &key : attemptKeys) {
                    const int fails = ++guard->m_extensionBackfillFailCounts[key];
                    if (fails >= 2) {
                        guard->m_extensionBackfillAttempted.insert(key);
                        guard->m_extensionBackfillFailCounts.erase(key);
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

void AppCore::propagatePreferenceToExtension(const Track &track, const std::string &recordingSubject,
                                             const std::string &preference, bool playbackCheckOnly)
{
    (void)(recordingSubject);
    if (m_shutdownStarted || !m_extensions || !track.hasServiceSource()) return;
    const auto route = serviceRouting()->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
    const bool routed = route.status == ServiceRouteResult::Status::Routed;
    const auto ref = MediaRef::fromUri(routed ? route.uri : track.path);
    if (!ref || ref->extensionId.empty() || ref->item.empty()) return;
    const std::string extId = ref->extensionId;
    if (!m_extensions->canSendTrackFeedback(extId)) return;

    const std::string itemKey = ref->item;
    const std::string targetConnectionId = routed ? route.connectionId : track.extensionConnectionId;
    const bool usesConnections = m_extensions->extensionUsesConnections(extId);
    if (usesConnections) {
        const std::string openConnectionId = m_extensions->activeConnectionId(extId);
        if (!routed || targetConnectionId.empty() || openConnectionId.empty() || openConnectionId != targetConnectionId) {
            muzaiten::native::logInfof("extension-feedback: skipping feedback for %s (%s)",
                  (extId).c_str(),
                  targetConnectionId.empty() ? "occurrence is unpinned" : "occurrence connection is not open");
            return;
        }
    } else if (!targetConnectionId.empty()) {
        muzaiten::native::logInfof("extension-feedback: skipping feedback for %s (extension does not use connections for pinned occurrence)",
              (extId).c_str());
        return;
    }
    if (!routed) return;
    const std::string cacheKey = extId + '|' + targetConnectionId + '|' + itemKey;

    std::string desiredFeedback;
    std::string desiredState;
    if (preference == "like") {
        desiredFeedback = "like";
        desiredState = "like";
    } else if (preference == "dislike") {
        if (m_extensionsWithoutDislike.contains(extId)) {
            desiredFeedback = "clear";
            desiredState = "indifferent";
        } else {
            desiredFeedback = "dislike";
            desiredState = "dislike";
        }
    } else {
        desiredFeedback = "clear";
        desiredState = "indifferent";
    }

    const std::string cachedState = mapValue(m_syncedServiceFeedback, cacheKey);
    const std::string observedState = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(track.extensionLikeStatus));
    const std::string knownRemote = !cachedState.empty() ? cachedState : observedState;

    if (playbackCheckOnly) {
        if (knownRemote == desiredState) return;
        if (desiredFeedback == "clear" && knownRemote.empty()) return;
    }

    const auto alive = m_alive.token();
    m_extensions->sendTrackFeedback(extId, itemKey, desiredFeedback,
        [this, alive, extId, itemKey, targetConnectionId, usesConnections, cacheKey, desiredFeedback, desiredState]
        (Async::Result<ExtensionTrackFeedbackResult> res) {
            if (!alive || m_shutdownStarted) return;
            AppCore *guard = this;
            if (res.ok()) {
                if (guard->m_syncedServiceFeedback.size() >= 4000) {
                    guard->m_syncedServiceFeedback.clear();
                }
                guard->m_syncedServiceFeedback.insert_or_assign(cacheKey, desiredState);
                return;
            }
            if (desiredFeedback == "dislike") {
                const std::string code = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(res.error.code));
                const std::string msg = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(res.error.message));
                const bool dislikeUnsupported = code == "unsupported"
                    || code == "unsupported_feedback"
                    || code == "invalid_feedback"
                    || code == "not_supported"
                    || msg.contains("dislike");
                if (dislikeUnsupported && guard->m_extensions) {
                    guard->m_extensionsWithoutDislike.insert(extId);
                    if (usesConnections && guard->m_extensions->activeConnectionId(extId) != targetConnectionId) {
                        muzaiten::native::logInfof("extension-feedback: skipping fallback feedback for %s (occurrence connection is no longer open)",
                              (extId).c_str());
                        return;
                    }
                    guard->m_extensions->sendTrackFeedback(extId, itemKey, "clear",
                        [guard, alive, cacheKey](Async::Result<ExtensionTrackFeedbackResult> clearRes) {
                            if (alive && !guard->m_shutdownStarted && clearRes.ok()) {
                                if (guard->m_syncedServiceFeedback.size() >= 4000) {
                                    guard->m_syncedServiceFeedback.clear();
                                }
                                guard->m_syncedServiceFeedback.insert_or_assign(cacheKey, "indifferent");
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
    if (track.localCatalogue && !track.localCatalogue->recording.empty()) {
        recording = track.localCatalogue->recording;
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
        const std::string prefStr = *prefView->value == Preference::Like
            ? "like"
            : "dislike";
        propagatePreferenceToExtension(track, recording, prefStr, /*playbackCheckOnly=*/true);
    } else if (prefView->state == PersonalState::Cleared) {
        const std::string cacheKey = ref->extensionId + '|'
            + route.connectionId + '|' + ref->item;
        const std::string cached = mapValue(m_syncedServiceFeedback, cacheKey);
        const std::string knownRemote = !cached.empty() ? cached : muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(track.extensionLikeStatus));
        if (knownRemote == "like" || knownRemote == "dislike") {
            propagatePreferenceToExtension(track, recording,
                                           "clear", /*playbackCheckOnly=*/true);
        }
    }
}


muzaiten::runtime::SourceDecisions AppCore::playbackSources(const muzaiten::runtime::SourceWindow &window,
    const muzaiten::runtime::SourceAvailability &availability,
    const muzaiten::runtime::SourcePreferences &preferences) const
{
    assert(m_ownerTid == std::this_thread::get_id());
    const auto index = m_catalogueOwner ? m_catalogueOwner->sourceIndex() : nullptr;
    return muzaiten::runtime::decideSources(index, window, availability, preferences);
}

muzaiten::runtime::SourceAvailability AppCore::serviceAvailability(const muzaiten::runtime::SourceWindow &window,
    muzaiten::runtime::SourceAvailability base) const
{
    assert(m_ownerTid == std::this_thread::get_id());
    const auto index = m_catalogueOwner ? m_catalogueOwner->sourceIndex() : nullptr;
    const auto routing = serviceRouting();
    return muzaiten::runtime::populateServiceAvailability(index, window, *routing, std::move(base));
}

muzaiten::runtime::SourceDecisions AppCore::playbackSources(const muzaiten::runtime::SourceWindow &window,
    const muzaiten::runtime::SourcePreferences &preferences) const
{
    assert(m_ownerTid == std::this_thread::get_id());
    const auto index = m_catalogueOwner ? m_catalogueOwner->sourceIndex() : nullptr;
    const auto availability = muzaiten::runtime::populateServiceAvailability(index, window, *serviceRouting());
    return muzaiten::runtime::decideSources(index, window, availability, preferences);
}

std::shared_ptr<const ServiceRoutingTable> AppCore::serviceRouting() const
{
    return m_extensions ? m_extensions->serviceRouting() : ServiceRoutingTable::empty();
}

#include "extensions/ServiceRouting.h"
#include "extensions/CatalogueObservation.h"
#include "core/Track.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "musicdata/TransformRecords.h"

#include "native/Log.h"
#include <array>
#include <atomic>

namespace {

std::atomic<std::uint64_t> g_observationPairConflicts{0};

std::optional<std::pair<QString, QString>> parseAccountInstance(const QString &instance)
{
    const QStringList parts = instance.split(QLatin1Char('/'));
    if (parts.size() < 3 || parts.at(0).isEmpty() || parts.at(1).isEmpty())
        return std::nullopt;
    return std::pair{parts.at(0), parts.at(1)};
}

bool recordingHasPersonalAnnotations(const muzaiten::domain::CoreStore &core,
                                     const std::string &listener,
                                     const std::string &recordingId)
{
    using namespace muzaiten::domain;
    if (recordingId.empty()) return false;
    if (!listener.empty()) {
        const std::array subjects{recordingId};
        if (const auto views = core.personalViews(listener, subjects); views && !views->empty()) {
            const auto &v = views->front();
            if (v.active.state != PersonalState::Unobserved
                || v.preference.state != PersonalState::Unobserved) {
                return true;
            }
        }
        for (const auto key : {RadioAnnotation::NeverRadio, RadioAnnotation::NoLearn, RadioAnnotation::ContentPin}) {
            if (const auto ann = core.groupedAnnotations(listener, recordingId, radioAnnotationKind(key));
                ann && !ann->heads.empty()) {
                return true;
            }
        }
    }
    if (const auto listened = core.hasPairedHistoryListen(recordingId); listened && *listened) {
        return true;
    }
    return false;
}

} // namespace

std::uint64_t observationPairConflictCount()
{
    return g_observationPairConflicts.load(std::memory_order_relaxed);
}

ExtensionObservationMatch resolveExtensionObservation(
    const muzaiten::domain::CoreStore &core,
    const ServiceRoutingTable &routing,
    const Track &track)
{
    using namespace ExtensionCatalogue;
    using muzaiten::musicdata::RecordKind;

    ExtensionObservationMatch match;
    if (!routing.observationOwnersReady()) return match;
    if (!track.extensionListingId.isEmpty()) {
        const std::string listingId = track.extensionListingId.toStdString();
        const auto held = core.find(listingId);
        if (held && *held && (*held)->kind == "listing") {
            try {
                const auto body = muzaiten::musicdata::decodeRecord((*held)->body);
                const auto storedScope = muzaiten::musicdata::textMember(body, "scope");
                const bool trackExplicitPublic = track.extensionListing && !track.extensionListing->accountScoped;
                const bool trackExplicitAccount = (track.extensionListing && track.extensionListing->accountScoped)
                    || !track.extensionConnectionId.isEmpty();

                if (storedScope == "public") {
                    const bool allowed = !trackExplicitAccount || [&] {
                        if (track.extensionConnectionId == extensionOwnerAccountToken) return false;
                        const auto heldRef = MediaRef::fromUri(track.path);
                        const QString extId = heldRef ? heldRef->extensionId
                            : (track.extensionListing ? track.extensionListing->ownerExtension : QString{});
                        const QString storedService = QString::fromStdString(
                            std::string(muzaiten::musicdata::textMember(body, "service")));
                        const QString storedKey = QString::fromStdString(
                            std::string(muzaiten::musicdata::textMember(body, "key")));
                        if (heldRef && storedKey != heldRef->item) return false;
                        const auto extEntry = !extId.isEmpty() ? routing.extension(extId) : std::nullopt;
                        if (extEntry && !extEntry->services.contains(storedService)) {
                            return false;
                        }
                        if (!track.extensionConnectionId.isEmpty()) {
                            return !extId.isEmpty()
                                && routing.connectionForAccountPin(extId, track.extensionConnectionId).has_value();
                        }
                        if (track.extensionListing && track.extensionListing->accountScoped) {
                            const QString &ownerAcct = track.extensionListing->ownerAccount;
                            if (ownerAcct == extensionOwnerAccountToken) {
                                return !extEntry || !extEntry->hasAccountConnections();
                            }
                            if (ownerAcct.isEmpty() || ownerAcct == QLatin1String("media")) {
                                return !extEntry || !extEntry->hasAccountConnections()
                                    || (!extEntry->activeConnectionId.isEmpty() && extEntry->eligibleAccounts().size() == 1);
                            }
                            return !extId.isEmpty()
                                && routing.connectionForAccountPin(extId, ownerAcct).has_value();
                        }
                        return false;
                    }();
                    if (allowed) {
                        const auto rec = core.recordingForHeldListing(listingId);
                        if (rec && *rec && !(*rec)->empty()) {
                            match.recordingId = **rec;
                            match.listingId = listingId;
                            match.scope = ObservationScope::Public;
                            match.fromHeldListing = true;
                            return match;
                        }
                    }
                } else if (storedScope == "account") {
                    // A held account-scoped listing is never accepted as public.
                    if (!trackExplicitPublic) {
                        QString storedExt;
                        QString storedAcct;
                        if (const auto owner = core.listingObservationOwner(listingId); owner && *owner) {
                            storedExt = QString::fromStdString((*owner)->extension);
                            storedAcct = QString::fromStdString((*owner)->account);
                        }
                        if (storedExt.isEmpty() || storedAcct.isEmpty()) {
                            const QString inst = QString::fromStdString(std::string(muzaiten::musicdata::textMember(body, "instance")));
                            if (const auto parsed = parseAccountInstance(inst)) {
                                storedExt = parsed->first;
                                storedAcct = parsed->second;
                            }
                        }
                        const auto accountMatchesPin = [&](const QString &pin) -> bool {
                            if (pin.isEmpty() || pin == extensionOwnerAccountToken) return false;
                            if (storedAcct == pin) return true;
                            if (const auto active = routing.connectionForAccountPin(storedExt, pin)) {
                                if (storedAcct == QLatin1String("media") || storedAcct == extensionOwnerAccountToken)
                                    return true;
                                if (storedAcct == *active) return true;
                                if (const auto ext = routing.extension(storedExt)) {
                                    if (storedAcct == ext->activeAccountId
                                        || ext->activeAccountConnectionIds.contains(storedAcct)) {
                                        return true;
                                    }
                                }
                            }
                            return false;
                        };
                        bool ownerAuthorized = false;
                        if (!storedExt.isEmpty() && !storedAcct.isEmpty()) {
                            if (!track.extensionConnectionId.isEmpty()) {
                                ownerAuthorized = accountMatchesPin(track.extensionConnectionId);
                            } else if (track.extensionListing && track.extensionListing->accountScoped
                                       && !track.extensionListing->ownerAccount.isEmpty()) {
                                ownerAuthorized = (track.extensionListing->ownerAccount == storedAcct)
                                    || accountMatchesPin(track.extensionListing->ownerAccount);
                            } else {
                                const auto ext = routing.extension(storedExt);
                                if (storedAcct == extensionOwnerAccountToken || storedAcct == QLatin1String("media")) {
                                    ownerAuthorized = !ext || !ext->hasAccountConnections()
                                        || (!ext->activeConnectionId.isEmpty() && ext->eligibleAccounts().size() == 1);
                                } else {
                                    ownerAuthorized = routing.connectionForAccountPin(storedExt, storedAcct).has_value();
                                }
                            }
                        }
                        if (ownerAuthorized) {
                            const auto rec = core.recordingForHeldListing(listingId);
                            if (rec && *rec && !(*rec)->empty()) {
                                match.recordingId = **rec;
                                match.listingId = listingId;
                                match.scope = ObservationScope::Account;
                                match.account = storedAcct;
                                match.fromHeldListing = true;
                                return match;
                            }
                        }
                    }
                }
            } catch (const muzaiten::musicdata::CodecError &) {
            }
        }
    }

    const auto route = routing.routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
    const auto owner = extensionTrackOwnerKey(track, &routing, &route);
    auto ref = MediaRef::fromUri(track.path);
    if (!ref && route.status == ServiceRouteResult::Status::Routed) {
        ref = MediaRef::fromUri(route.uri);
    }
    if (!ref && owner) {
        ref = MediaRef::fromUri(owner->uri);
    }
    if (!ref || ref->extensionId.isEmpty() || ref->item.isEmpty()) return match;

    const auto ext = routing.extension(ref->extensionId);
    const auto refs = routing.derivePlaybackRefs(ref->extensionId, ref->item);

    const auto tryPair = [&](const ObservationIdentity &subjectCoord,
                             const ObservationIdentity &listingCoord,
                             ExtensionObservationMatch &out) -> bool {
        out = {};
        std::string heldListingId;
        if (listingCoord.valid()) {
            const auto lstRes = core.observationIdentity(listingCoord);
            if (!lstRes) {
                if (lstRes.error().detail == "observation_identity_collision") {
                    out.collisionRefused = true;
                    return true;
                }
            } else if (*lstRes && !(*lstRes)->empty()) {
                heldListingId = **lstRes;
                const auto rec = core.recordingForHeldListing(heldListingId);
                if (rec && *rec && !(*rec)->empty()) {
                    out.recordingId = **rec;
                    out.listingId = heldListingId;
                    out.scope = listingCoord.scope;
                    out.account = listingCoord.account;
                    out.fromHeldListing = true;
                    return true;
                }
            } else if (listingCoord.scope == ObservationScope::Public) {
                const auto pubPair = core.publicListingPair(
                    listingCoord.ref.service.toStdString(), listingCoord.ref.key.toStdString());
                if (pubPair && *pubPair) {
                    out.recordingId = (*pubPair)->recordingId;
                    out.listingId = (*pubPair)->listingId;
                    out.scope = ObservationScope::Public;
                    out.fromHeldListing = true;
                    return true;
                }
            }
        }
        if (!subjectCoord.valid()) return false;
        const auto recRes = core.observationIdentity(subjectCoord);
        if (!recRes) {
            if (recRes.error().detail == "observation_identity_collision") {
                out.collisionRefused = true;
                return true;
            }
            return false;
        }
        if (!*recRes || (*recRes)->empty()) return false;
        out.recordingId = **recRes;
        out.scope = subjectCoord.scope;
        out.account = subjectCoord.account;
        if (!heldListingId.empty()) out.listingId = heldListingId;
        return true;
    };

    const bool explicitPublicListing = track.extensionListing && !track.extensionListing->accountScoped;
    const bool explicitAccountListing = track.extensionListing && track.extensionListing->accountScoped;
    const bool canResolvePublic = effectiveExtensionScope(
        routing, ref->extensionId, ReportedScope::Public,
        refs.subjectRef, refs.listingRef.service) == ObservationScope::Public;

    // An explicitly public track resolves strictly in the public lane and never falls back to account data,
    // while still enforcing any saved account pin carried on the row.
    if (explicitPublicListing) {
        if (!track.extensionConnectionId.isEmpty()) {
            if (track.extensionConnectionId == extensionOwnerAccountToken
                || !routing.connectionForAccountPin(ref->extensionId, track.extensionConnectionId).has_value()) {
                return match;
            }
        }
        if (canResolvePublic) {
            (void)tryPair(ObservationIdentity::publicCoordinate(refs.subjectRef, RecordKind::Recording),
                          ObservationIdentity::publicCoordinate(refs.listingRef, RecordKind::Listing),
                          match);
        }
        return match;
    }

    QStringList authorizedAccounts;
    bool allowLegacyMedia = false;
    if (!track.extensionConnectionId.isEmpty()) {
        if (track.extensionConnectionId == extensionOwnerAccountToken) return match;
        if (const auto active = routing.connectionForAccountPin(ref->extensionId, track.extensionConnectionId)) {
            if (!active->isEmpty()) authorizedAccounts.append(*active);
            if (!authorizedAccounts.contains(track.extensionConnectionId))
                authorizedAccounts.append(track.extensionConnectionId);
            if (ext) {
                for (const QString &connId : ext->activeAccountConnectionIds) {
                    if (!connId.isEmpty() && !authorizedAccounts.contains(connId))
                        authorizedAccounts.append(connId);
                }
            }
            const bool isLegacyListing = explicitAccountListing
                && (track.extensionListing->ownerAccount.isEmpty()
                    || track.extensionListing->ownerAccount == QLatin1String("media")
                    || track.extensionListing->ownerAccount == extensionOwnerAccountToken);
            allowLegacyMedia = isLegacyListing || !ext || ext->eligibleAccounts().size() <= 1;
        } else {
            return match;
        }
    } else if (explicitAccountListing && !track.extensionListing->ownerAccount.isEmpty()
               && track.extensionListing->ownerAccount != QLatin1String("media")
               && track.extensionListing->ownerAccount != extensionOwnerAccountToken) {
        if (const auto active = routing.connectionForAccountPin(ref->extensionId, track.extensionListing->ownerAccount)) {
            if (!active->isEmpty()) authorizedAccounts.append(*active);
            if (!authorizedAccounts.contains(track.extensionListing->ownerAccount))
                authorizedAccounts.append(track.extensionListing->ownerAccount);
            if (ext) {
                for (const QString &connId : ext->activeAccountConnectionIds) {
                    if (!connId.isEmpty() && !authorizedAccounts.contains(connId))
                        authorizedAccounts.append(connId);
                }
            }
            allowLegacyMedia = !ext || ext->eligibleAccounts().size() <= 1;
        } else {
            return match;
        }
    } else if (explicitAccountListing
               && track.extensionListing->ownerAccount == extensionOwnerAccountToken
               && ext && ext->hasAccountConnections()) {
        return match;
    } else if (explicitAccountListing
               && (track.extensionListing->ownerAccount.isEmpty()
                   || track.extensionListing->ownerAccount == QLatin1String("media"))
               && ext && ext->hasAccountConnections()
               && (ext->activeConnectionId.isEmpty() || ext->eligibleAccounts().size() != 1)) {
        return match;
    } else if (owner && !owner->isPublic() && owner->account != QLatin1String("media")) {
        if (owner->account == extensionOwnerAccountToken) {
            if (!ext || !ext->hasAccountConnections()) {
                authorizedAccounts.append(QString(extensionOwnerAccountToken));
                allowLegacyMedia = true;
            }
        } else {
            authorizedAccounts.append(owner->account);
            if (ext) {
                for (const QString &connId : ext->activeAccountConnectionIds) {
                    if (!connId.isEmpty() && !authorizedAccounts.contains(connId))
                        authorizedAccounts.append(connId);
                }
                if (ext->eligibleAccounts().size() == 1)
                    allowLegacyMedia = true;
            }
        }
    } else if (!ext || !ext->hasAccountConnections()) {
        authorizedAccounts.append(QString(extensionOwnerAccountToken));
        allowLegacyMedia = true;
    }

    ExtensionObservationMatch accountMatch;
    for (const QString &account : authorizedAccounts) {
        if (tryPair(ObservationIdentity::accountCoordinate(ref->extensionId, account, refs.subjectRef, RecordKind::Recording),
                    ObservationIdentity::accountCoordinate(ref->extensionId, account, refs.listingRef, RecordKind::Listing),
                    accountMatch)) {
            break;
        }
    }
    if (accountMatch.collisionRefused) return accountMatch;

    ExtensionObservationMatch legacyMatch;
    if (allowLegacyMedia) {
        const Reference legacyRef{ref->extensionId, QStringLiteral("recording"), ref->item};
        (void)tryPair(ObservationIdentity::accountCoordinate(ref->extensionId, QStringLiteral("media"), legacyRef, RecordKind::Recording),
                      ObservationIdentity::accountCoordinate(ref->extensionId, QStringLiteral("media"), legacyRef, RecordKind::Listing),
                      legacyMatch);
        if (legacyMatch.collisionRefused) return legacyMatch;
    }

    if (accountMatch.found() && legacyMatch.found() && accountMatch.recordingId != legacyMatch.recordingId) {
        const auto install = core.installation();
        const std::string listener = install ? install->listener : std::string{};
        const bool legacyAnnotated = recordingHasPersonalAnnotations(core, listener, legacyMatch.recordingId);
        const bool accountAnnotated = recordingHasPersonalAnnotations(core, listener, accountMatch.recordingId);
        if (legacyAnnotated) {
            if (accountAnnotated) {
                const auto count = g_observationPairConflicts.fetch_add(1, std::memory_order_relaxed) + 1;
                muzaiten::native::logWarnf("observation_pair_conflict ext=%s key=%s legacy=%s account=%s conflicts=%llu",
                    qPrintable(ref->extensionId), qPrintable(ref->item),
                    legacyMatch.recordingId.c_str(), accountMatch.recordingId.c_str(),
                    static_cast<unsigned long long>(count));
                legacyMatch.pairConflict = true;
            }
            return legacyMatch;
        }
    }
    if (accountMatch.found()) return accountMatch;
    if (legacyMatch.found()) return legacyMatch;

    if (canResolvePublic) {
        (void)tryPair(ObservationIdentity::publicCoordinate(refs.subjectRef, RecordKind::Recording),
                      ObservationIdentity::publicCoordinate(refs.listingRef, RecordKind::Listing),
                      match);
    }
    return match;
}

ExtensionObservationMatch resolveExtensionObservation(
    const muzaiten::domain::CoreStore &core,
    const ServiceRoutingTable &routing,
    const MediaRef &ref,
    const QString &connectionPin)
{
    Track stub;
    stub.path = ref.toUri();
    stub.extensionConnectionId = connectionPin;
    return resolveExtensionObservation(core, routing, stub);
}

std::optional<std::string> resolveCatalogueItemObservation(
    const muzaiten::domain::CoreStore &core,
    const ServiceRoutingTable &routing,
    const ExtensionCatalogue::Session &session,
    const ExtensionCatalogue::Item &item,
    muzaiten::musicdata::RecordKind recordKind,
    bool *collisionRefused)
{
    using namespace ExtensionCatalogue;
    if (collisionRefused) *collisionRefused = false;
    if (!routing.observationOwnersReady()) return std::nullopt;
    const auto lookup = [&](const ObservationIdentity &coord) -> std::optional<std::string> {
        if (!coord.valid()) return std::nullopt;
        const auto res = core.observationIdentity(coord);
        if (!res) {
            if (res.error().detail == "observation_identity_collision" && collisionRefused)
                *collisionRefused = true;
            return std::nullopt;
        }
        return *res;
    };

    const auto lookupListingRecording = [&](const ObservationIdentity &listingCoord) -> std::optional<std::string> {
        const auto listingId = lookup(listingCoord);
        if (listingId && !listingId->empty()) {
            const auto rec = core.recordingForHeldListing(*listingId);
            if (rec && *rec && !(*rec)->empty()) return *rec;
            return std::nullopt;
        }
        if (listingCoord.scope == ObservationScope::Public && listingCoord.valid()) {
            const auto pubPair = core.publicListingPair(
                listingCoord.ref.service.toStdString(), listingCoord.ref.key.toStdString());
            if (pubPair && *pubPair && !(*pubPair)->recordingId.empty())
                return (*pubPair)->recordingId;
        }
        return std::nullopt;
    };

    const auto ext = routing.extension(session.extension);
    bool accountPinAuthorized = true;
    if (!session.connection.id.isEmpty()) {
        if (session.connection.id == extensionOwnerAccountToken
            || !routing.connectionForAccountPin(session.extension, session.connection.id).has_value()) {
            accountPinAuthorized = false;
        }
    }
    QStringList sessionAccounts;
    if (accountPinAuthorized && !session.connection.id.isEmpty() && session.connection.id != extensionOwnerAccountToken) {
        sessionAccounts.append(session.connection.id);
        if (ext && ext->activeConnectionId == session.connection.id) {
            for (const QString &connId : ext->activeAccountConnectionIds) {
                if (!connId.isEmpty() && !sessionAccounts.contains(connId))
                    sessionAccounts.append(connId);
            }
        }
    } else if (session.connection.id.isEmpty() && (!ext || !ext->hasAccountConnections())) {
        sessionAccounts.append(QString(extensionOwnerAccountToken));
    }

    const QStringList declaredServices = routing.declaredServices(session.extension);
    const bool publicListing = item.listing.has_value()
        && isEffectivePublicCatalogueSource(routing, session.extension, item.source, item.listing->source.ref.service)
        && isPublicCatalogueListing(declaredServices, item);
    const bool effectivePublic = isEffectivePublicCatalogueSource(
        routing, session.extension, item.source,
        publicListing ? item.listing->source.ref.service : QString{})
        && isPublicCatalogueSubject(declaredServices, item);

    if (recordKind == muzaiten::musicdata::RecordKind::Recording && item.listing.has_value()) {
        if (publicListing) {
            if (auto found = lookupListingRecording(
                    ObservationIdentity::publicCoordinate(item.listing->source.ref, muzaiten::musicdata::RecordKind::Listing))) {
                return found;
            }
            if (collisionRefused && *collisionRefused) return std::nullopt;
        } else if (effectivePublic) {
            for (const QString &account : sessionAccounts) {
                if (auto found = lookupListingRecording(ObservationIdentity::accountCoordinate(
                        session.extension, account, item.listing->source.ref, muzaiten::musicdata::RecordKind::Listing))) {
                    return found;
                }
                if (collisionRefused && *collisionRefused) return std::nullopt;
            }
        }
    }

    if (effectivePublic) {
        if (auto found = lookup(ObservationIdentity::publicCoordinate(item.source.ref, recordKind)))
            return found;
        if (collisionRefused && *collisionRefused) return std::nullopt;
        if (recordKind == muzaiten::musicdata::RecordKind::Recording) {
            if (publicListing && !item.listing->source.ref.key.isEmpty()) {
                Track pubStub;
                pubStub.path = MediaRef{session.extension, item.listing->source.ref.key}.toUri();
                pubStub.extensionListing = TrackListingIdentity{
                    .service = item.listing->source.ref.service,
                    .key = item.listing->source.ref.key,
                    .ownerExtension = {},
                    .ownerAccount = {},
                    .instance = {},
                    .accountScoped = false,
                };
                const auto playback = resolveExtensionObservation(core, routing, pubStub);
                if (playback.collisionRefused && collisionRefused) *collisionRefused = true;
                if (playback.found()) return playback.recordingId;
            } else if (item.listing && !item.listing->source.ref.key.isEmpty()) {
                const auto playback = resolveExtensionObservation(
                    core, routing, MediaRef{session.extension, item.listing->source.ref.key}, session.connection.id);
                if (playback.collisionRefused && collisionRefused) *collisionRefused = true;
                if (playback.found()) return playback.recordingId;
            } else if (!item.listing && !item.source.ref.key.isEmpty()) {
                Track pubStub;
                pubStub.path = MediaRef{session.extension, item.source.ref.key}.toUri();
                pubStub.extensionListing = TrackListingIdentity{
                    .service = item.source.ref.service,
                    .key = item.source.ref.key,
                    .ownerExtension = {},
                    .ownerAccount = {},
                    .instance = {},
                    .accountScoped = false,
                };
                const auto playback = resolveExtensionObservation(core, routing, pubStub);
                if (playback.collisionRefused && collisionRefused) *collisionRefused = true;
                if (playback.found()) return playback.recordingId;
            }
        }
        return std::nullopt;
    }

    std::optional<std::string> directAccount;
    if (recordKind == muzaiten::musicdata::RecordKind::Recording && item.listing.has_value()) {
        for (const QString &account : sessionAccounts) {
            directAccount = lookupListingRecording(ObservationIdentity::accountCoordinate(
                session.extension, account, item.listing->source.ref, muzaiten::musicdata::RecordKind::Listing));
            if (collisionRefused && *collisionRefused) return std::nullopt;
            if (directAccount) break;
        }
    }
    if (!directAccount) {
        for (const QString &account : sessionAccounts) {
            directAccount = lookup(ObservationIdentity::accountCoordinate(
                session.extension, account, item.source.ref, recordKind));
            if (collisionRefused && *collisionRefused) return std::nullopt;
            if (directAccount) break;
        }
    }

    const QString fallbackKey = (item.listing && !item.listing->source.ref.key.isEmpty())
        ? item.listing->source.ref.key
        : item.source.ref.key;
    if (recordKind == muzaiten::musicdata::RecordKind::Recording && !fallbackKey.isEmpty()) {
        const bool allowLegacyMedia = !ext || !ext->hasAccountConnections() || ext->eligibleAccounts().size() <= 1;
        if (directAccount) {
            if (allowLegacyMedia) {
                const Reference legacyRef{session.extension, QStringLiteral("recording"), fallbackKey};
                const auto legacyRec = lookup(ObservationIdentity::accountCoordinate(
                    session.extension, QStringLiteral("media"), legacyRef, muzaiten::musicdata::RecordKind::Recording));
                if (collisionRefused && *collisionRefused) return std::nullopt;
                if (legacyRec && *legacyRec != *directAccount) {
                    const auto install = core.installation();
                    const std::string listener = install ? install->listener : std::string{};
                    if (recordingHasPersonalAnnotations(core, listener, *legacyRec)) {
                        if (recordingHasPersonalAnnotations(core, listener, *directAccount)) {
                            const auto count = g_observationPairConflicts.fetch_add(1, std::memory_order_relaxed) + 1;
                            muzaiten::native::logWarnf("observation_pair_conflict ext=%s key=%s legacy=%s account=%s conflicts=%llu",
                                qPrintable(session.extension), qPrintable(fallbackKey),
                                legacyRec->c_str(), directAccount->c_str(),
                                static_cast<unsigned long long>(count));
                        }
                        return legacyRec;
                    }
                }
            }
            return directAccount;
        }
        const auto playback = resolveExtensionObservation(
            core, routing, MediaRef{session.extension, fallbackKey}, session.connection.id);
        if (playback.collisionRefused && collisionRefused) *collisionRefused = true;
        if (playback.found()) return playback.recordingId;
    }
    if (!directAccount && accountPinAuthorized) {
        if (recordKind == muzaiten::musicdata::RecordKind::Recording && item.listing.has_value()
            && effectiveExtensionScope(routing, session.extension, ReportedScope::Public,
                                       item.source.ref, item.listing->source.ref.service)
                == ObservationScope::Public) {
            directAccount = lookupListingRecording(ObservationIdentity::publicCoordinate(
                item.listing->source.ref, muzaiten::musicdata::RecordKind::Listing));
            if (collisionRefused && *collisionRefused) return std::nullopt;
        }
        if (!directAccount
            && effectiveExtensionScope(routing, session.extension, ReportedScope::Public, item.source.ref)
                == ObservationScope::Public) {
            directAccount = lookup(ObservationIdentity::publicCoordinate(item.source.ref, recordKind));
            if (collisionRefused && *collisionRefused) return std::nullopt;
        }
    }
    return directAccount;
}

Track::PersistedDisplayFields sharedExtensionDisplayFields(
    const Track &track,
    const muzaiten::domain::CoreStore *core,
    const ServiceRoutingTable *routing,
    const PublicMetadataCacheLookup &publicCacheLookup,
    const muzaiten::domain::CoreViewOptions *viewOptions)
{
    using namespace ExtensionCatalogue;
    using namespace muzaiten::domain;
    using muzaiten::musicdata::RecordKind;

    Track::PersistedDisplayFields out = track.persistedDisplayFields(Track::Destination::Private);
    if (!track.hasServiceSource() && track.extensionListingId.isEmpty())
        return out;

    // Shared boundaries never read title or duration from the row's own display fields.
    out.title.clear();
    out.durationMs = 0;
    if (routing && !routing->observationOwnersReady()) return out;

    if (track.extensionListing && track.extensionListing->accountScoped)
        return out;

    const CoreViewOptions effectiveOptions = viewOptions ? *viewOptions : CoreViewOptions{};
    const std::string fallbackRec = (track.localCatalogue && !track.localCatalogue->recording.isEmpty())
        ? track.localCatalogue->recording.toStdString()
        : std::string{};

    std::string publicListingId;
    bool resolvedAccountScoped = false;
    if (core) {
        if (!track.extensionListingId.isEmpty()) {
            const std::string candidate = track.extensionListingId.toStdString();
            if (const auto held = core->find(candidate); held && *held && (*held)->kind == "listing") {
                try {
                    const auto body = muzaiten::musicdata::decodeRecord((*held)->body);
                    if (muzaiten::musicdata::textMember(body, "scope") == "public")
                        publicListingId = candidate;
                    else
                        resolvedAccountScoped = true;
                } catch (const muzaiten::musicdata::CodecError &) {
                }
            }
        }
        if (resolvedAccountScoped) return out;

        std::string resolvedRecId = fallbackRec;
        if (publicListingId.empty() && routing
            && (track.isPublicExtensionListing() || track.extensionConnectionId.isEmpty())) {
            auto ref = MediaRef::fromUri(track.path);
            if (!ref) {
                const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
                if (route.status == ServiceRouteResult::Status::Routed)
                    ref = MediaRef::fromUri(route.uri);
            }
            if (ref && !ref->extensionId.isEmpty() && !ref->item.isEmpty()) {
                const auto refs = routing->derivePlaybackRefs(ref->extensionId, ref->item);
                if (effectiveExtensionScope(*routing, ref->extensionId, ReportedScope::Public,
                                            refs.subjectRef, refs.listingRef.service)
                    == ExtensionCatalogue::ObservationScope::Public) {
                    const auto lstObs = core->observationIdentity(
                        muzaiten::domain::ObservationIdentity::publicCoordinate(
                            refs.listingRef.service.toStdString(),
                            refs.listingRef.item.toStdString(),
                            refs.listingRef.key.toStdString(),
                            RecordKind::Listing));
                    if (lstObs && *lstObs && !(*lstObs)->empty())
                        publicListingId = **lstObs;
                    if (resolvedRecId.empty()) {
                        const auto recObs = core->observationIdentity(
                            muzaiten::domain::ObservationIdentity::publicCoordinate(
                                refs.subjectRef.service.toStdString(),
                                refs.subjectRef.item.toStdString(),
                                refs.subjectRef.key.toStdString(),
                                RecordKind::Recording));
                        if (recObs && *recObs && !(*recObs)->empty())
                            resolvedRecId = **recObs;
                    }
                }
            }
        }
        if (!publicListingId.empty()) {
            if (const auto pub = core->publicListingCatalogueDisplay(publicListingId, resolvedRecId, effectiveOptions);
                pub && (pub->hasCatalogueMetadata || !pub->title.empty() || pub->durationMs > 0)) {
                out.title = QString::fromStdString(pub->title);
                out.durationMs = static_cast<qint64>(pub->durationMs);
                if (!out.title.isEmpty() && out.durationMs > 0)
                    return out;
            }
        }
    }

    const bool knownPublic = track.isPublicExtensionListing() || !publicListingId.empty();
    if (publicCacheLookup && (knownPublic || track.extensionConnectionId.isEmpty())) {
        if (const auto cached = publicCacheLookup(track); cached && cached->found) {
            if (out.title.isEmpty() && !cached->title.isEmpty())
                out.title = cached->title;
            if (out.durationMs <= 0 && cached->durationMs > 0)
                out.durationMs = cached->durationMs;
        }
    }
    return out;
}

Track::PersistedDisplayFields extensionFacingDisplayFields(
    const Track &track,
    const QString &extensionId,
    const QString &connectionId,
    const QSet<QString> &allowedConnections,
    const muzaiten::domain::CoreStore *core,
    const ServiceRoutingTable *routing,
    const PublicMetadataCacheLookup &publicCacheLookup,
    const muzaiten::domain::CoreViewOptions *viewOptions)
{
    using namespace ExtensionCatalogue;
    using namespace muzaiten::domain;

    if (!track.hasServiceSource() && track.extensionListingId.isEmpty())
        return track.persistedDisplayFields(Track::Destination::Private);

    if (routing && !routing->observationOwnersReady())
        return sharedExtensionDisplayFields(track, core, routing, publicCacheLookup, viewOptions);

    const auto connMatches = [&](const QString &candidate) {
        if (candidate.isEmpty()) return connectionId.isEmpty();
        return candidate == connectionId || allowedConnections.contains(candidate);
    };

    const auto extEntry = routing ? routing->extension(extensionId) : std::nullopt;
    const bool connectionlessCaller = extEntry ? !extEntry->hasAccountConnections() : connectionId.isEmpty();

    bool isPublicListing = false;
    bool isOwnedAccountRow = false;
    if (core && !track.extensionListingId.isEmpty()) {
        const std::string listingId = track.extensionListingId.toStdString();
        if (const auto held = core->find(listingId); held && *held && (*held)->kind == "listing") {
            try {
                const auto body = muzaiten::musicdata::decodeRecord((*held)->body);
                const auto scope = muzaiten::musicdata::textMember(body, "scope");
                if (scope == "public") {
                    isPublicListing = true;
                } else if (scope == "account") {
                    std::vector<std::string> allowedServices;
                    if (routing) {
                        for (const QString &svc : routing->declaredServices(extensionId))
                            allowedServices.push_back(svc.toStdString());
                    }
                    const std::string ext = extensionId.toStdString();
                    const auto checkOwner = [&](const QString &conn) {
                        const auto owned = core->ownsListing(ext, conn.toStdString(), listingId, allowedServices);
                        return owned && *owned;
                    };
                    if (!connectionId.isEmpty() && checkOwner(connectionId)) {
                        isOwnedAccountRow = true;
                    } else if (connectionId.isEmpty() && connectionlessCaller && checkOwner({})) {
                        isOwnedAccountRow = true;
                    } else {
                        for (const QString &cid : allowedConnections) {
                            if (cid != connectionId && checkOwner(cid)) {
                                isOwnedAccountRow = true;
                                break;
                            }
                        }
                    }
                }
            } catch (const muzaiten::musicdata::CodecError &) {
            }
        }
    }

    if (!isPublicListing && !isOwnedAccountRow) {
        if (track.extensionListing) {
            if (!track.extensionListing->accountScoped) {
                isPublicListing = true;
            } else {
                const QString &ownerExt = track.extensionListing->ownerExtension;
                const QString &ownerAcct = track.extensionListing->ownerAccount;
                const auto ref = MediaRef::fromUri(track.path);
                const bool extMatches = ownerExt.isEmpty()
                    ? (ref && ref->extensionId == extensionId)
                    : (ownerExt == extensionId);
                if (extMatches) {
                    if (ownerAcct == extensionOwnerAccountToken) {
                        isOwnedAccountRow = connectionlessCaller;
                    } else if (!ownerAcct.isEmpty() && ownerAcct != QLatin1String("media")) {
                        isOwnedAccountRow = connMatches(ownerAcct);
                    } else if (!track.extensionConnectionId.isEmpty()) {
                        isOwnedAccountRow = connMatches(track.extensionConnectionId);
                    } else {
                        isOwnedAccountRow = connectionlessCaller;
                    }
                }
            }
        } else {
            const auto ref = MediaRef::fromUri(track.path);
            if (ref && ref->extensionId == extensionId) {
                if (!track.extensionConnectionId.isEmpty()
                    && track.extensionConnectionId != extensionOwnerAccountToken) {
                    isOwnedAccountRow = connMatches(track.extensionConnectionId);
                } else if (track.extensionConnectionId.isEmpty() && connectionlessCaller) {
                    isOwnedAccountRow = true;
                } else if (track.extensionConnectionId.isEmpty()) {
                    isPublicListing = true;
                }
            } else {
                isPublicListing = true;
            }
        }
    }

    if (isOwnedAccountRow)
        return track.persistedDisplayFields(Track::Destination::Private);

    if (isPublicListing && track.hasAccountDisplayMetadata()
        && track.accountDisplaySuppliedBy(extensionId, connectionId, allowedConnections)) {
        return track.persistedDisplayFields(Track::Destination::Private);
    }

    return sharedExtensionDisplayFields(track, core, routing, publicCacheLookup, viewOptions);
}

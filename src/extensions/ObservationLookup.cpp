#include "extensions/ServiceRouting.h"
#include "extensions/CatalogueObservation.h"
#include "core/Track.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "musicdata/TransformRecords.h"

#include "native/Log.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <string>
#include <vector>

namespace {

std::atomic<std::uint64_t> g_observationPairConflicts{0};

bool containsStr(const std::vector<std::string> &vec, std::string_view value)
{
    return std::ranges::find(vec, value) != vec.end();
}

std::optional<std::pair<std::string, std::string>> parseAccountInstance(std::string_view instance)
{
    const auto firstSlash = instance.find('/');
    if (firstSlash == std::string_view::npos || firstSlash == 0) return std::nullopt;
    const auto secondSlash = instance.find('/', firstSlash + 1);
    if (secondSlash == std::string_view::npos || secondSlash == firstSlash + 1) return std::nullopt;
    return std::pair{std::string(instance.substr(0, firstSlash)),
                     std::string(instance.substr(firstSlash + 1, secondSlash - firstSlash - 1))};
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
    if (!track.extensionListingId.empty()) {
        const std::string &listingId = track.extensionListingId;
        const auto held = core.find(listingId);
        if (held && *held && (*held)->kind == "listing") {
            try {
                const auto body = muzaiten::musicdata::decodeRecord((*held)->body);
                const auto storedScope = muzaiten::musicdata::textMember(body, "scope");
                const bool trackExplicitPublic = track.extensionListing && !track.extensionListing->accountScoped;
                const bool trackExplicitAccount = (track.extensionListing && track.extensionListing->accountScoped)
                    || !track.extensionConnectionId.empty();

                if (storedScope == "public") {
                    const bool allowed = !trackExplicitAccount || [&] {
                        if (track.extensionConnectionId == extensionOwnerAccountToken) return false;
                        const auto heldRef = MediaRef::fromUri(track.path);
                        const std::string extId = heldRef ? heldRef->extensionId
                            : (track.extensionListing ? track.extensionListing->ownerExtension : std::string{});
                        const std::string storedService(muzaiten::musicdata::textMember(body, "service"));
                        const std::string storedKey(muzaiten::musicdata::textMember(body, "key"));
                        if (heldRef && storedKey != heldRef->item) return false;
                        const auto extEntry = !extId.empty() ? routing.extension(extId) : std::nullopt;
                        if (extEntry && !containsStr(extEntry->services, storedService)) {
                            return false;
                        }
                        if (!track.extensionConnectionId.empty()) {
                            return !extId.empty()
                                && routing.connectionForAccountPin(extId, track.extensionConnectionId).has_value();
                        }
                        if (track.extensionListing && track.extensionListing->accountScoped) {
                            const std::string &ownerAcct = track.extensionListing->ownerAccount;
                            if (ownerAcct == extensionOwnerAccountToken) {
                                return !extEntry || !extEntry->hasAccountConnections();
                            }
                            if (ownerAcct.empty() || ownerAcct == "media") {
                                return !extEntry || !extEntry->hasAccountConnections()
                                    || (!extEntry->activeConnectionId.empty() && extEntry->eligibleAccounts().size() == 1);
                            }
                            return !extId.empty()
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
                        std::string storedExt;
                        std::string storedAcct;
                        if (const auto owner = core.listingObservationOwner(listingId); owner && *owner) {
                            storedExt = (*owner)->extension;
                            storedAcct = (*owner)->account;
                        }
                        if (storedExt.empty() || storedAcct.empty()) {
                            const auto inst = muzaiten::musicdata::textMember(body, "instance");
                            if (const auto parsed = parseAccountInstance(inst)) {
                                storedExt = parsed->first;
                                storedAcct = parsed->second;
                            }
                        }
                        const auto accountMatchesPin = [&](const std::string &pin) -> bool {
                            if (pin.empty() || pin == extensionOwnerAccountToken) return false;
                            if (storedAcct == pin) return true;
                            if (const auto active = routing.connectionForAccountPin(storedExt, pin)) {
                                if (storedAcct == "media" || storedAcct == extensionOwnerAccountToken)
                                    return true;
                                if (storedAcct == *active) return true;
                                if (const auto ext = routing.extension(storedExt)) {
                                    if (storedAcct == ext->activeAccountId
                                        || containsStr(ext->activeAccountConnectionIds, storedAcct)) {
                                        return true;
                                    }
                                }
                            }
                            return false;
                        };
                        bool ownerAuthorized = false;
                        if (!storedExt.empty() && !storedAcct.empty()) {
                            if (!track.extensionConnectionId.empty()) {
                                ownerAuthorized = accountMatchesPin(track.extensionConnectionId);
                            } else if (track.extensionListing && track.extensionListing->accountScoped
                                       && !track.extensionListing->ownerAccount.empty()) {
                                ownerAuthorized = (track.extensionListing->ownerAccount == storedAcct)
                                    || accountMatchesPin(track.extensionListing->ownerAccount);
                            } else {
                                const auto ext = routing.extension(storedExt);
                                if (storedAcct == extensionOwnerAccountToken || storedAcct == "media") {
                                    ownerAuthorized = !ext || !ext->hasAccountConnections()
                                        || (!ext->activeConnectionId.empty() && ext->eligibleAccounts().size() == 1);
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
    if (!ref || ref->extensionId.empty() || ref->item.empty()) return match;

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
                    out.account = listingCoord.account.toStdString();
                    out.fromHeldListing = true;
                    return true;
                }
            } else if (listingCoord.scope == ObservationScope::Public) {
                const auto pubPair = core.publicListingPair(
                    listingCoord.ref.service, listingCoord.ref.key);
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
        out.account = subjectCoord.account.toStdString();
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
        if (!track.extensionConnectionId.empty()) {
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

    std::vector<std::string> authorizedAccounts;
    bool allowLegacyMedia = false;
    if (!track.extensionConnectionId.empty()) {
        if (track.extensionConnectionId == extensionOwnerAccountToken) return match;
        if (const auto active = routing.connectionForAccountPin(ref->extensionId, track.extensionConnectionId)) {
            if (!active->empty()) authorizedAccounts.push_back(*active);
            if (!containsStr(authorizedAccounts, track.extensionConnectionId))
                authorizedAccounts.push_back(track.extensionConnectionId);
            if (ext) {
                for (const std::string &connId : ext->activeAccountConnectionIds) {
                    if (!connId.empty() && !containsStr(authorizedAccounts, connId))
                        authorizedAccounts.push_back(connId);
                }
            }
            const bool isLegacyListing = explicitAccountListing
                && (track.extensionListing->ownerAccount.empty()
                    || track.extensionListing->ownerAccount == "media"
                    || track.extensionListing->ownerAccount == extensionOwnerAccountToken);
            allowLegacyMedia = isLegacyListing || !ext || ext->eligibleAccounts().size() <= 1;
        } else {
            return match;
        }
    } else if (explicitAccountListing && !track.extensionListing->ownerAccount.empty()
               && track.extensionListing->ownerAccount != "media"
               && track.extensionListing->ownerAccount != extensionOwnerAccountToken) {
        if (const auto active = routing.connectionForAccountPin(ref->extensionId, track.extensionListing->ownerAccount)) {
            if (!active->empty()) authorizedAccounts.push_back(*active);
            if (!containsStr(authorizedAccounts, track.extensionListing->ownerAccount))
                authorizedAccounts.push_back(track.extensionListing->ownerAccount);
            if (ext) {
                for (const std::string &connId : ext->activeAccountConnectionIds) {
                    if (!connId.empty() && !containsStr(authorizedAccounts, connId))
                        authorizedAccounts.push_back(connId);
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
               && (track.extensionListing->ownerAccount.empty()
                   || track.extensionListing->ownerAccount == "media")
               && ext && ext->hasAccountConnections()
               && (ext->activeConnectionId.empty() || ext->eligibleAccounts().size() != 1)) {
        return match;
    } else if (owner && !owner->isPublic() && owner->account != "media") {
        if (owner->account == extensionOwnerAccountToken) {
            if (!ext || !ext->hasAccountConnections()) {
                authorizedAccounts.emplace_back(extensionOwnerAccountToken);
                allowLegacyMedia = true;
            }
        } else {
            authorizedAccounts.push_back(owner->account);
            if (ext) {
                for (const std::string &connId : ext->activeAccountConnectionIds) {
                    if (!connId.empty() && !containsStr(authorizedAccounts, connId))
                        authorizedAccounts.push_back(connId);
                }
                if (ext->eligibleAccounts().size() == 1)
                    allowLegacyMedia = true;
            }
        }
    } else if (!ext || !ext->hasAccountConnections()) {
        authorizedAccounts.emplace_back(extensionOwnerAccountToken);
        allowLegacyMedia = true;
    }

    const QString extIdQ = QString::fromStdString(ref->extensionId);
    ExtensionObservationMatch accountMatch;
    for (const std::string &account : authorizedAccounts) {
        const QString accountQ = QString::fromStdString(account);
        if (tryPair(ObservationIdentity::accountCoordinate(extIdQ, accountQ, refs.subjectRef, RecordKind::Recording),
                    ObservationIdentity::accountCoordinate(extIdQ, accountQ, refs.listingRef, RecordKind::Listing),
                    accountMatch)) {
            break;
        }
    }
    if (accountMatch.collisionRefused) return accountMatch;

    ExtensionObservationMatch legacyMatch;
    if (allowLegacyMedia) {
        const Reference legacyRef{ref->extensionId, "recording", ref->item};
        (void)tryPair(ObservationIdentity::accountCoordinate(extIdQ, QStringLiteral("media"), legacyRef, RecordKind::Recording),
                      ObservationIdentity::accountCoordinate(extIdQ, QStringLiteral("media"), legacyRef, RecordKind::Listing),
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
                    ref->extensionId.c_str(), ref->item.c_str(),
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
    const std::string &connectionPin)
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
                listingCoord.ref.service, listingCoord.ref.key);
            if (pubPair && *pubPair && !(*pubPair)->recordingId.empty())
                return (*pubPair)->recordingId;
        }
        return std::nullopt;
    };

    const std::string sessionExtStd = session.extension.toStdString();
    const std::string sessionConnStd = session.connection.id.toStdString();
    const auto ext = routing.extension(sessionExtStd);
    bool accountPinAuthorized = true;
    if (!sessionConnStd.empty()) {
        if (sessionConnStd == extensionOwnerAccountToken
            || !routing.connectionForAccountPin(sessionExtStd, sessionConnStd).has_value()) {
            accountPinAuthorized = false;
        }
    }
    QStringList sessionAccounts;
    if (accountPinAuthorized && !sessionConnStd.empty() && sessionConnStd != extensionOwnerAccountToken) {
        sessionAccounts.append(session.connection.id);
        if (ext && ext->activeConnectionId == sessionConnStd) {
            for (const std::string &connId : ext->activeAccountConnectionIds) {
                const QString qConn = QString::fromStdString(connId);
                if (!qConn.isEmpty() && !sessionAccounts.contains(qConn))
                    sessionAccounts.append(qConn);
            }
        }
    } else if (sessionConnStd.empty() && (!ext || !ext->hasAccountConnections())) {
        sessionAccounts.append(QString::fromUtf8(extensionOwnerAccountToken.data(),
                                                 static_cast<qsizetype>(extensionOwnerAccountToken.size())));
    }

    QStringList declaredServices;
    for (const std::string &svc : routing.declaredServices(sessionExtStd))
        declaredServices.append(QString::fromStdString(svc));
    const bool publicListing = item.listing.has_value()
        && isEffectivePublicCatalogueSource(routing, sessionExtStd, item.source, item.listing->source.ref.service)
        && isPublicCatalogueListing(declaredServices, item);
    const bool effectivePublic = isEffectivePublicCatalogueSource(
        routing, sessionExtStd, item.source,
        publicListing ? item.listing->source.ref.service : std::string{})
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
            if (publicListing && !item.listing->source.ref.key.empty()) {
                Track pubStub;
                pubStub.path = MediaRef{sessionExtStd, item.listing->source.ref.key}.toUri();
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
            } else if (item.listing && !item.listing->source.ref.key.empty()) {
                const auto playback = resolveExtensionObservation(
                    core, routing, MediaRef{sessionExtStd, item.listing->source.ref.key}, sessionConnStd);
                if (playback.collisionRefused && collisionRefused) *collisionRefused = true;
                if (playback.found()) return playback.recordingId;
            } else if (!item.listing && !item.source.ref.key.empty()) {
                Track pubStub;
                pubStub.path = MediaRef{sessionExtStd, item.source.ref.key}.toUri();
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

    const std::string fallbackKey = (item.listing && !item.listing->source.ref.key.empty())
        ? item.listing->source.ref.key
        : item.source.ref.key;
    if (recordKind == muzaiten::musicdata::RecordKind::Recording && !fallbackKey.empty()) {
        const bool allowLegacyMedia = !ext || !ext->hasAccountConnections() || ext->eligibleAccounts().size() <= 1;
        if (directAccount) {
            if (allowLegacyMedia) {
                const Reference legacyRef{sessionExtStd, "recording", fallbackKey};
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
                                sessionExtStd.c_str(), fallbackKey.c_str(),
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
            core, routing, MediaRef{sessionExtStd, fallbackKey}, sessionConnStd);
        if (playback.collisionRefused && collisionRefused) *collisionRefused = true;
        if (playback.found()) return playback.recordingId;
    }
    if (!directAccount && accountPinAuthorized) {
        if (recordKind == muzaiten::musicdata::RecordKind::Recording && item.listing.has_value()
            && effectiveExtensionScope(routing, sessionExtStd, ReportedScope::Public,
                                       item.source.ref, item.listing->source.ref.service)
                == ObservationScope::Public) {
            directAccount = lookupListingRecording(ObservationIdentity::publicCoordinate(
                item.listing->source.ref, muzaiten::musicdata::RecordKind::Listing));
            if (collisionRefused && *collisionRefused) return std::nullopt;
        }
        if (!directAccount
            && effectiveExtensionScope(routing, sessionExtStd, ReportedScope::Public, item.source.ref)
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
    if (!track.hasServiceSource() && track.extensionListingId.empty())
        return out;

    // Shared boundaries never read title or duration from the row's own display fields.
    out.title.clear();
    out.durationMs = 0;
    if (routing && !routing->observationOwnersReady()) return out;

    if (track.extensionListing && track.extensionListing->accountScoped)
        return out;

    const CoreViewOptions effectiveOptions = viewOptions ? *viewOptions : CoreViewOptions{};
    const std::string fallbackRec = (track.localCatalogue && !track.localCatalogue->recording.empty())
        ? track.localCatalogue->recording
        : std::string{};

    std::string publicListingId;
    bool resolvedAccountScoped = false;
    if (core) {
        if (!track.extensionListingId.empty()) {
            const std::string &candidate = track.extensionListingId;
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
            && (track.isPublicExtensionListing() || track.extensionConnectionId.empty())) {
            auto ref = MediaRef::fromUri(track.path);
            if (!ref) {
                const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
                if (route.status == ServiceRouteResult::Status::Routed)
                    ref = MediaRef::fromUri(route.uri);
            }
            if (ref && !ref->extensionId.empty() && !ref->item.empty()) {
                const auto refs = routing->derivePlaybackRefs(ref->extensionId, ref->item);
                if (effectiveExtensionScope(*routing, ref->extensionId, ReportedScope::Public,
                                            refs.subjectRef, refs.listingRef.service)
                    == ExtensionCatalogue::ObservationScope::Public) {
                    const auto lstObs = core->observationIdentity(
                        muzaiten::domain::ObservationIdentity::publicCoordinate(
                            refs.listingRef.service,
                            refs.listingRef.item,
                            refs.listingRef.key,
                            RecordKind::Listing));
                    if (lstObs && *lstObs && !(*lstObs)->empty())
                        publicListingId = **lstObs;
                    if (resolvedRecId.empty()) {
                        const auto recObs = core->observationIdentity(
                            muzaiten::domain::ObservationIdentity::publicCoordinate(
                                refs.subjectRef.service,
                                refs.subjectRef.item,
                                refs.subjectRef.key,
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
                out.title = pub->title;
                out.durationMs = static_cast<std::int64_t>(pub->durationMs);
                if (!out.title.empty() && out.durationMs > 0)
                    return out;
            }
        }
    }

    const bool knownPublic = track.isPublicExtensionListing() || !publicListingId.empty();
    if (publicCacheLookup && (knownPublic || track.extensionConnectionId.empty())) {
        if (const auto cached = publicCacheLookup(track); cached && cached->found) {
            if (out.title.empty() && !cached->title.empty())
                out.title = cached->title;
            if (out.durationMs <= 0 && cached->durationMs > 0)
                out.durationMs = cached->durationMs;
        }
    }
    return out;
}

Track::PersistedDisplayFields extensionFacingDisplayFields(
    const Track &track,
    const std::string &extensionId,
    const std::string &connectionId,
    const std::unordered_set<std::string> &allowedConnections,
    const muzaiten::domain::CoreStore *core,
    const ServiceRoutingTable *routing,
    const PublicMetadataCacheLookup &publicCacheLookup,
    const muzaiten::domain::CoreViewOptions *viewOptions)
{
    using namespace ExtensionCatalogue;
    using namespace muzaiten::domain;

    if (!track.hasServiceSource() && track.extensionListingId.empty())
        return track.persistedDisplayFields(Track::Destination::Private);

    if (routing && !routing->observationOwnersReady())
        return sharedExtensionDisplayFields(track, core, routing, publicCacheLookup, viewOptions);

    const auto connMatches = [&](const std::string &candidate) {
        if (candidate.empty()) return connectionId.empty();
        return candidate == connectionId || allowedConnections.contains(candidate);
    };

    const auto extEntry = routing ? routing->extension(extensionId) : std::nullopt;
    const bool connectionlessCaller = extEntry ? !extEntry->hasAccountConnections() : connectionId.empty();

    bool isPublicListing = false;
    bool isOwnedAccountRow = false;
    if (core && !track.extensionListingId.empty()) {
        const std::string &listingId = track.extensionListingId;
        if (const auto held = core->find(listingId); held && *held && (*held)->kind == "listing") {
            try {
                const auto body = muzaiten::musicdata::decodeRecord((*held)->body);
                const auto scope = muzaiten::musicdata::textMember(body, "scope");
                if (scope == "public") {
                    isPublicListing = true;
                } else if (scope == "account") {
                    const std::vector<std::string> allowedServices =
                        routing ? routing->declaredServices(extensionId) : std::vector<std::string>{};
                    const auto checkOwner = [&](const std::string &conn) {
                        const auto owned = core->ownsListing(extensionId, conn, listingId, allowedServices);
                        return owned && *owned;
                    };
                    if (!connectionId.empty() && checkOwner(connectionId)) {
                        isOwnedAccountRow = true;
                    } else if (connectionId.empty() && connectionlessCaller && checkOwner({})) {
                        isOwnedAccountRow = true;
                    } else {
                        for (const std::string &cid : allowedConnections) {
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
                const std::string &ownerExt = track.extensionListing->ownerExtension;
                const std::string &ownerAcct = track.extensionListing->ownerAccount;
                const auto ref = MediaRef::fromUri(track.path);
                const bool extMatches = ownerExt.empty()
                    ? (ref && ref->extensionId == extensionId)
                    : (ownerExt == extensionId);
                if (extMatches) {
                    if (ownerAcct == extensionOwnerAccountToken) {
                        isOwnedAccountRow = connectionlessCaller;
                    } else if (!ownerAcct.empty() && ownerAcct != "media") {
                        isOwnedAccountRow = connMatches(ownerAcct);
                    } else if (!track.extensionConnectionId.empty()) {
                        isOwnedAccountRow = connMatches(track.extensionConnectionId);
                    } else {
                        isOwnedAccountRow = connectionlessCaller;
                    }
                }
            }
        } else {
            const auto ref = MediaRef::fromUri(track.path);
            if (ref && ref->extensionId == extensionId) {
                if (!track.extensionConnectionId.empty()
                    && track.extensionConnectionId != extensionOwnerAccountToken) {
                    isOwnedAccountRow = connMatches(track.extensionConnectionId);
                } else if (track.extensionConnectionId.empty() && connectionlessCaller) {
                    isOwnedAccountRow = true;
                } else if (track.extensionConnectionId.empty()) {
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

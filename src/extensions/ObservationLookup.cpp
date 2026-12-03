#include "extensions/ServiceRouting.h"
#include "core/Track.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "musicdata/TransformRecords.h"

#include <QDebug>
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
                    if (!trackExplicitAccount) {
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
        if (listingCoord.valid()) {
            const auto lstRes = core.observationIdentity(listingCoord);
            if (!lstRes && lstRes.error().detail == "observation_identity_collision") {
                out = {};
                out.collisionRefused = true;
                return true;
            }
            if (lstRes && *lstRes) out.listingId = **lstRes;
        }
        return true;
    };

    const bool explicitPublicListing = track.extensionListing && !track.extensionListing->accountScoped;
    const bool explicitAccountListing = track.extensionListing && track.extensionListing->accountScoped;
    const bool explicitAccount = explicitAccountListing || !track.extensionConnectionId.isEmpty();
    const bool publicEligible = !explicitAccount
        && effectiveExtensionScope(routing, ref->extensionId, ReportedScope::Public,
                                   refs.subjectRef, refs.listingRef.service) == ObservationScope::Public;

    // An explicitly public track resolves strictly in the public lane and never falls back to account data.
    if (explicitPublicListing) {
        if (publicEligible) {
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
                qWarning() << "observation_pair_conflict"
                           << "ext=" << ref->extensionId << "key=" << ref->item
                           << "legacy=" << QString::fromStdString(legacyMatch.recordingId)
                           << "account=" << QString::fromStdString(accountMatch.recordingId)
                           << "conflicts=" << count;
                legacyMatch.pairConflict = true;
            }
            return legacyMatch;
        }
    }
    if (accountMatch.found()) return accountMatch;
    if (legacyMatch.found()) return legacyMatch;

    if (!explicitAccount && publicEligible) {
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

    const auto ext = routing.extension(session.extension);
    const bool playable = recordKind == muzaiten::musicdata::RecordKind::Recording
        || item.kind == SubjectKind::Recording || item.kind == SubjectKind::Track;
    const QString listingSvc = playable ? routing.primaryService(session.extension) : QString{};
    const bool effectivePublic = isEffectivePublicCatalogueSource(
        routing, session.extension, item.source, listingSvc);
    if (effectivePublic) {
        if (auto found = lookup(ObservationIdentity::publicCoordinate(item.source.ref, recordKind)))
            return found;
        if (collisionRefused && *collisionRefused) return std::nullopt;
        if (recordKind == muzaiten::musicdata::RecordKind::Recording && !item.source.ref.key.isEmpty()) {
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
        return std::nullopt;
    }

    std::optional<std::string> directAccount;
    if (!session.connection.id.isEmpty() && session.connection.id != extensionOwnerAccountToken) {
        directAccount = lookup(ObservationIdentity::accountCoordinate(
            session.extension, session.connection.id, item.source.ref, recordKind));
        if (collisionRefused && *collisionRefused) return std::nullopt;
        if (!directAccount && ext && ext->activeConnectionId == session.connection.id) {
            for (const QString &connId : ext->activeAccountConnectionIds) {
                if (connId.isEmpty() || connId == session.connection.id) continue;
                directAccount = lookup(ObservationIdentity::accountCoordinate(
                    session.extension, connId, item.source.ref, recordKind));
                if (collisionRefused && *collisionRefused) return std::nullopt;
                if (directAccount) break;
            }
        }
    }

    if (recordKind == muzaiten::musicdata::RecordKind::Recording && !item.source.ref.key.isEmpty()) {
        const bool allowLegacyMedia = !ext || !ext->hasAccountConnections() || ext->eligibleAccounts().size() <= 1;
        if (directAccount) {
            if (allowLegacyMedia) {
                const Reference legacyRef{session.extension, QStringLiteral("recording"), item.source.ref.key};
                const auto legacyRec = lookup(ObservationIdentity::accountCoordinate(
                    session.extension, QStringLiteral("media"), legacyRef, muzaiten::musicdata::RecordKind::Recording));
                if (collisionRefused && *collisionRefused) return std::nullopt;
                if (legacyRec && *legacyRec != *directAccount) {
                    const auto install = core.installation();
                    const std::string listener = install ? install->listener : std::string{};
                    if (recordingHasPersonalAnnotations(core, listener, *legacyRec)) {
                        if (recordingHasPersonalAnnotations(core, listener, *directAccount)) {
                            const auto count = g_observationPairConflicts.fetch_add(1, std::memory_order_relaxed) + 1;
                            qWarning() << "observation_pair_conflict"
                                       << "ext=" << session.extension << "key=" << item.source.ref.key
                                       << "legacy=" << QString::fromStdString(*legacyRec)
                                       << "account=" << QString::fromStdString(*directAccount)
                                       << "conflicts=" << count;
                        }
                        return legacyRec;
                    }
                }
            }
            return directAccount;
        }
        const auto playback = resolveExtensionObservation(
            core, routing, MediaRef{session.extension, item.source.ref.key}, session.connection.id);
        if (playback.collisionRefused && collisionRefused) *collisionRefused = true;
        if (playback.found()) return playback.recordingId;
    }
    return directAccount;
}

#include "app/AppCore.h"

#include "core/MediaRef.h"
#include "domain/DomainCoordinator.h"
#include "extensions/ExtensionHost.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/Crypto.h"
#include "native/Json.h"
#include "native/ScopeGuard.h"
#include "player/PlayerCore.h"
#include "projections/HistoryAffinityProjection.h"

#include <algorithm>
#include <format>
#include <utility>

namespace {

constexpr int firstListenRetryMs = 1000;
constexpr int lastListenRetryMs = 60'000;
constexpr std::size_t maxWaitingListens = 1000;
constexpr std::size_t maxWaitingListenBytes = 8 * 1024 * 1024;

std::size_t listenBytes(const muzaiten::domain::ListenCommand &command)
{
    return command.at.size() + command.source.size() + command.display.size() + command.snapshot.size();
}

} // namespace

StoreFile AppCore::legacyHistoryFile() const
{
    return m_selectedHistory ? StoreFile{} : m_stores.history(false);
}

void AppCore::historyFailed(const std::string &error)
{
    m_historyStorageFailed = true;
    notice(std::format("Listening history write failed: {}", error), 15000);
}

void AppCore::recoverScrobbleDelivery()
{
    using namespace muzaiten;
    const auto snapshot = domain::HistoryStore::open(*m_selectedHistory);
    if (!snapshot) {
        historyFailed(snapshot.error().detail);
        return;
    }
    for (;;) {
        const auto staged = m_delivery->staged(128);
        if (staged.empty()) break;
        for (const auto &id : staged) {
            const auto row = snapshot->find(id);
            if (!row) {
                historyFailed(row.error().detail);
                return;
            }
            const bool native = *row && musicdata::textMember(musicdata::decodeRecord((*row)->body), "witness") == "native-player";
            if (!(native ? m_delivery->accept(id) : m_delivery->discard(id))) {
                historyFailed(m_delivery->lastError());
                return;
            }
        }
    }
}

void AppCore::recoverSelectedSessionListens()
{
    using namespace muzaiten::domain;
    if (m_shutdownStarted) return;
    const auto snapshot = HistoryStore::open(*m_selectedHistory);
    if (!snapshot) return historyFailed(snapshot.error().detail);
    if (!m_startupListenFrontier) {
        const auto installed = snapshot->installation();
        if (!installed) return historyFailed(installed.error().detail);
        // Only the startup owner has reconciled these receipts with its write
        // witness. Live writes publish their association after acknowledgement.
        m_startupListenFrontier = installed->frontier;
    }
    const auto pending = snapshot->nextNativeListenAssociation(*m_startupListenFrontier);
    if (!pending) return historyFailed(pending.error().detail);
    if (*pending) {
        publishSelectedSessionListen((*pending)->listen, (*pending)->scope, true);
        return;
    }
    for (;;) {
        auto staged = m_delivery->nextSessionListen();
        if (!staged) return historyFailed(staged.error());
        if (!*staged) return;
        const auto &row = **staged;
        const auto accepted = snapshot->hasNativeListenReceipt(row.listen);
        if (!accepted) return historyFailed(accepted.error().detail);
        if (!*accepted) {
            if (!m_delivery->retireSessionListen(row.listen))
                return historyFailed(m_delivery->lastError());
            continue;
        }
        m_extensions->correlateSessionListen(
            row.extension, row.session, row.listen, row.recording, row.occurrence, row.connection,
            [this, id = row.listen](bool ok, const std::string &problem) {
                if (!ok) return historyFailed(problem);
                if (!m_delivery->retireSessionListen(id))
                    return historyFailed(m_delivery->lastError());
                recoverSelectedSessionListens();
            });
        return;
    }
}

void AppCore::finishSelectedListen()
{
    if (--m_pendingSelectedListens == 0) {
        if (auto finished = std::exchange(m_selectedListensDrained, {})) finished();
    }
}

void AppCore::publishSelectedSessionListen(const std::string &id, const muzaiten::domain::NativeListenAssociation &scope,
    bool recovering)
{
    using namespace muzaiten::domain;
    ++m_pendingSelectedListens;
    const auto retired = [this, recovering](CoreResult<void> result) {
        if (!result) historyFailed(result.error().detail);
        finishSelectedListen();
        if (result && recovering) recoverSelectedSessionListens();
    };
    m_extensions->correlateSessionListen(scope.extension, scope.session, id,
        scope.recording, scope.occurrence, scope.connection,
        [this, id, retired](bool ok, const std::string &problem) {
            if (!ok) {
                historyFailed(problem);
                finishSelectedListen();
                return;
            }
            const auto sent = m_catalogueOwner->submit(m_alive.token(), RetireNativeListenAssociation{id}, retired);
            if (!sent) retired(std::unexpected(sent.error()));
        });
}

void AppCore::recordSelectedListen(const Track &track, std::int64_t startedAt, const std::vector<std::string> &owed,
    std::function<void()> accepted)
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;
    if (!m_catalogueOwner) return historyFailed("History writer is unavailable");
    ListenCommand command{TypeId::mint("listen").format(), {}, {}, {}, {}};
    auto at = object();
    setMember(at, "utc", Value{static_cast<std::uint64_t>(startedAt) * 1000});
    setMember(at, "precision", stringValue("second"));
    setMember(at, "anchor", stringValue("start"));
    command.at = encodeRecord(at);
    const auto displayFields = track.persistedDisplayFields(Track::Destination::Private);
    auto display = object();
    setMember(display, "title", stringValue(displayFields.title));
    setMember(display, "artist", stringValue(displayFields.artistName));
    setMember(display, "album", stringValue(displayFields.albumTitle));
    setMember(display, "duration_ms", Value{static_cast<std::uint64_t>(std::max<std::int64_t>(0, displayFields.durationMs))});
    command.display = encodeRecord(display);
    const auto core = CoreStore::open(m_selectedHistory->corePath());
    if (core) {
        const auto held = [&](const std::string &candidate, std::string_view kind) {
            if (candidate.empty()) return std::string();
            const auto row = core->find(candidate);
            return row && *row && (*row)->kind == kind ? candidate : std::string();
        };
        if (track.localCatalogue)
            command.recording = held(track.localCatalogue->recording, "recording");
        if (command.recording.empty() && track.hasServiceSource()) {
            const auto routing = m_extensions ? m_extensions->serviceRouting() : ServiceRoutingTable::empty();
            const auto match = resolveExtensionObservation(*core, *routing, track);
            if (match.found())
                command.recording = held(match.recordingId, "recording");
        }
        if (!track.queueOccurrenceId.empty()) {
            if (const auto occurrence = core->holdsOccurrence(track.queueOccurrenceId); occurrence && *occurrence)
                command.occurrence = track.queueOccurrenceId;
        }
        auto source = object();
        if (track.localFile) {
            if (const auto file = held(track.localFile->id, "file"); !file.empty())
                setMember(source, "file", stringValue(file));
        }
        if (command.recording.empty() && !track.path.empty()) {
            const auto selected = core->ratingSelection(track.path);
            if (selected && *selected) {
                command.recording = (*selected)->recording;
                if (get<Value::Map>(&source)->empty())
                    setMember(source, "file", stringValue((*selected)->file));
            }
        }
        if (!track.queueOccurrenceBody.empty() && get<Value::Map>(&source)->empty()) {
            const auto &raw = track.queueOccurrenceBody;
            const auto occurrence = decodeRecord(ByteView(raw.data(), raw.size()));
            if (command.recording.empty())
                command.recording = held(std::string(textMember(occurrence, "recording")), "recording");
            const auto listing = held(std::string(textMember(occurrence, "bound_to")), "listing");
            const auto connection = held(std::string(textMember(occurrence, "connection")), "connection");
            if (!listing.empty() && !connection.empty()) {
                setMember(source, "listing", stringValue(listing));
                setMember(source, "connection", stringValue(connection));
            }
        }
        if (get<Value::Map>(&source)->empty()) {
            const std::string activeListing = m_player && !m_player->activeSource().listingId.empty()
                ? m_player->activeSource().listingId : track.extensionListingId;
            if (const auto listing = held(activeListing, "listing"); !listing.empty()) {
                setMember(source, "listing", stringValue(listing));
                std::string activeConn = m_player ? m_player->activeSource().connectionId : std::string{};
                if (activeConn.empty() && m_extensions) {
                    const auto route = m_extensions->serviceRouting()->routeTrack(track);
                    if (route.status == ServiceRouteResult::Status::Routed)
                        activeConn = route.connectionId;
                }
                if (const auto connection = held(activeConn, "connection"); !connection.empty())
                    setMember(source, "connection", stringValue(connection));
            }
        }
        if (!get<Value::Map>(&source)->empty()) command.source = encodeRecord(source);
    }
    command.snapshot = muzaiten::native::dumpJson(ListenHistoryStore::trackSnapshot(track));
    if (m_player && m_extensions && track.hasServiceSource()) {
        if (const auto scope = m_player->admittedReportScope(track)) {
            std::string extId = m_player->activeSource().extensionId;
            if (extId.empty()) {
                const auto route = m_extensions->serviceRouting()->routeTrack(track);
                if (route.status == ServiceRouteResult::Status::Routed) extId = route.extensionId;
            }
            if (extId.empty()) {
                if (const auto ref = MediaRef::fromUri(track.path)) extId = ref->extensionId;
            }
            if (!extId.empty()) {
                command.association.emplace(extId, scope->sessionId,
                    command.recording, track.queueOccurrenceId, scope->connectionId);
            }
        }
    }
    const std::size_t bytes = listenBytes(command);
    if (m_waitingListens.size() >= maxWaitingListens || m_waitingListenBytes + bytes > maxWaitingListenBytes)
        return historyFailed("Too many listens wait to be saved");
    ++m_pendingSelectedListens;
    m_playingListenId = command.id;
    m_waitingListenBytes += bytes;
    m_waitingListens.push_back({std::move(command), track, startedAt, owed, std::move(accepted)});
    saveWaitingListens();
}

void AppCore::saveWaitingListens()
{
    using namespace muzaiten::domain;
    if (m_listenInFlight || m_waitingListens.empty()) return;
    m_listenRetry.stop();
    auto &listen = m_waitingListens.front();
    if (!listen.staged)
        listen.staged = m_delivery->owe({listen.command.id, listen.startedAt, listen.track}, listen.owed, false) >= 0;
    m_listenInFlight = true;
    m_listenTriedAtClose = m_shutdownStarted;
    const auto sent = m_catalogueOwner->submit(m_alive.token(), listen.command,
        [this](CoreResult<NativeListenOutcome> result) { waitingListenAttempted(std::move(result)); });
    if (!sent) waitingListenAttempted(std::unexpected(sent.error()));
}

void AppCore::waitingListenAttempted(muzaiten::domain::CoreResult<muzaiten::domain::NativeListenOutcome> result)
{
    using enum muzaiten::domain::CoreErrorCode;
    m_listenInFlight = false;
    if (!result && (result.error().code == Storage || result.error().code == Busy
            || result.error().code == Unopened || result.error().code == RecoveryRequired)) {
        // The write may have landed all the same. The next attempt under the
        // same ID then finds it, and what the listen owes stays staged.
        if (!m_shutdownStarted) {
            if (m_listenRetryMs == 0) notice(std::format("Listening history write failed: {}", result.error().detail), 15000);
            m_listenRetryMs = std::clamp(m_listenRetryMs * 2, firstListenRetryMs, lastListenRetryMs);
            m_listenRetry.setSingleShot(true);
            m_listenRetry.onTimeout([this] { saveWaitingListens(); });
            m_listenRetry.start(m_listenRetryMs);
            return;
        }
        // An attempt from before the close is not the last one.
        if (!m_listenTriedAtClose) return saveWaitingListens();
        historyFailed(result.error().detail);
        for (auto lost = std::exchange(m_waitingListens, {}).size(); lost > 0; --lost) finishSelectedListen();
        return;
    }
    const auto listen = std::move(m_waitingListens.front());
    m_waitingListens.pop_front();
    m_waitingListenBytes -= listenBytes(listen.command);
    m_listenRetryMs = 0;
    const auto drained = muzaiten::native::makeScopeGuard([this] {
        saveWaitingListens();
        finishSelectedListen();
    });
    if (!result) return historyFailed(result.error().detail);

    const std::string &id = listen.command.id;
    if (m_playingListenId == id) m_acceptedPlayingListenId = id;
    if (const auto &association = listen.command.association) {
        if (m_player) m_player->attachListenId(association->session, id);
        publishSelectedSessionListen(id, *association);
    }
    const std::string projPath = muzaiten::projections::historyAffinityProjectionPath(*m_selectedHistory);
    if (const auto delta = muzaiten::projections::HistoryAffinityRegistry::deltaFor(projPath)) {
        const auto &track = listen.track;
        delta->recordListen(track.localFile ? track.localFile->id : std::string{},
            !listen.command.recording.empty() ? listen.command.recording
                : (track.localCatalogue ? track.localCatalogue->canonicalRecording : std::string{}),
            listen.startedAt, /*isImported=*/false);
    }
    if ((!listen.staged && m_delivery->owe({id, listen.startedAt, listen.track}, listen.owed, false) < 0)
        || !m_delivery->accept(id))
        return historyFailed(m_delivery->lastError());
    listen.accepted();
}

void AppCore::releaseWaitingListens(const std::vector<std::string> &destinations)
{
    for (auto &listen : m_waitingListens)
        std::erase_if(listen.owed, [&](const std::string &id) { return std::ranges::contains(destinations, id); });
}

bool AppCore::recordSelectedHistoryEvent(std::string kind, const muzaiten::native::Json &body)
{
    using namespace muzaiten::domain;
    using muzaiten::musicdata::TypeId;
    if (!m_catalogueOwner) return false;
    auto sent = m_catalogueOwner->submit(m_alive.token(), HistoryRuntimeRecord{TypeId::mint("evidence").format(),
        std::move(kind), muzaiten::native::dumpJson(body)}, [this](CoreResult<void> result) {
            if (!result) historyFailed(result.error().detail);
        });
    if (!sent) historyFailed(sent.error().detail);
    return bool(sent);
}

namespace {

std::string backfillId(std::string_view prefix, const muzaiten::native::Json &coordinate)
{
    const auto json = muzaiten::native::dumpJsonSafe(coordinate);
    const auto digest = muzaiten::native::sha256Bytes(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(json.data()), json.size()));
    muzaiten::musicdata::TypeId::Entropy entropy{};
    std::copy_n(digest.data(), entropy.size(), entropy.begin());
    return muzaiten::musicdata::TypeId::mint(prefix, 0, entropy).format();
}

muzaiten::musicdata::Value backfillEvidence(std::string_view id, std::string_view subject,
    std::string_view kind, std::int64_t when, muzaiten::musicdata::Value value)
{
    using namespace muzaiten::musicdata;
    auto body = object();
    setMember(body, "id", stringValue(id));
    setMember(body, "subject", stringValue(subject));
    setMember(body, "kind", stringValue(kind));
    setMember(body, "class", stringValue("private"));
    setMember(body, "at", Value{static_cast<std::uint64_t>(when) * 1000});
    setMember(body, "method", stringValue("provider-backfill"));
    setMember(body, "attribution", object());
    setMember(body, "value", std::move(value));
    return body;
}

} // namespace

void AppCore::publishBackfillPage(std::string account, ScrobbleBackfill::Observations rows,
    ScrobbleBackfill::PageReply reply)
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;
    if (!m_catalogueOwner || m_shutdownStarted)
        return reply(0, "History writer is unavailable");
    const auto core = CoreStore::open(m_selectedHistory->corePath());
    if (!core) return reply(0, core.error().detail);
    const auto installation = core->installation();
    const auto history = HistoryStore::open(*m_selectedHistory);
    if (!installation || !history) return reply(0, "History installation is unavailable");
    const auto historyInstallation = history->installation();
    if (!historyInstallation) return reply(0, historyInstallation.error().detail);
    using muzaiten::native::Json;
    const bool imports = std::holds_alternative<std::vector<ListenHistoryStore::ImportedListen>>(rows);
    const std::string service = imports ? ListenHistoryStore::ListenBrainz : ListenHistoryStore::LastFm;
    const auto lineageId = backfillId("history", Json::array({installation->listener, service, account}));
    auto lineage = object();
    setMember(lineage, "id", stringValue(lineageId));
    setMember(lineage, "listener", stringValue(installation->listener));
    setMember(lineage, "kind", stringValue("imported"));
    std::vector<CatalogueItem> batch{{RecordKind::History, encodeRecord(lineage)}};
    const auto match = [&core](const std::string &path, const std::string &mbid) -> std::string {
        if (!mbid.empty()) {
            const auto result = core->identifierLookup("musicbrainz-recording:" + mbid);
            if (result && result->state == IdentifierLookupState::Unique)
                return result->matches.front().canonical;
        }
        if (path.empty()) return {};
        const auto selected = core->ratingSelection(path);
        return selected && *selected ? (*selected)->recording : std::string();
    };
    if (imports) {
        for (const auto &row : std::get<std::vector<ListenHistoryStore::ImportedListen>>(rows)) {
            const Json coordinate = Json::array({lineageId, row.providerRow});
            const auto id = backfillId("listen", coordinate);
            // An already imported observation retains its original matching
            // decision even if the catalogue has changed since the first read.
            const auto existing = history->find(id);
            if (!existing) return reply(0, existing.error().detail);
            if (*existing) continue;
            auto listen = object();
            setMember(listen, "id", stringValue(id));
            setMember(listen, "history", stringValue(lineageId));
            setMember(listen, "origin", stringValue(historyInstallation->writerOrigin));
            setMember(listen, "witness", stringValue("provider-row"));
            auto at = object();
            setMember(at, "utc", Value{static_cast<std::uint64_t>(row.listenedAtSecs) * 1000});
            setMember(at, "precision", stringValue("second"));
            setMember(at, "anchor", stringValue("start"));
            setMember(listen, "at", std::move(at));
            auto display = object();
            setMember(display, "artist", stringValue(row.artist));
            setMember(display, "title", stringValue(row.title));
            setMember(display, "album", stringValue(row.album));
            setMember(listen, "display", std::move(display));
            if (const auto recording = match(row.matchedTrackPath, row.mbRecordingId); !recording.empty())
                setMember(listen, "recording", stringValue(recording));
            batch.push_back({RecordKind::Listen, encodeRecord(listen)});
            const auto providerJson = muzaiten::native::dumpJson(Json{
                {"provider", service},
                {"account", account},
                {"row", row.providerRow},
                {"listened_at", row.listenedAtSecs},
                {"title", row.title},
                {"artist", row.artist},
                {"album", row.album},
                {"recording_mbid", row.mbRecordingId},
                {"source_row", muzaiten::native::parseJsonObject(row.providerEvidence).value_or(Json::object())},
            });
            const Bytes provider(reinterpret_cast<const std::uint8_t *>(providerJson.data()),
                                 reinterpret_cast<const std::uint8_t *>(providerJson.data() + providerJson.size()));
            auto evidence = backfillEvidence(backfillId("evidence", coordinate), id, "provider-row/1",
                row.listenedAtSecs, Value{provider});
            batch.push_back({RecordKind::Evidence, encodeRecord(evidence)});
        }
    } else {
        for (const auto &row : std::get<std::vector<ListenHistoryStore::PlaycountBaseline>>(rows)) {
            auto value = object();
            setMember(value, "source", stringValue(service));
            setMember(value, "artist", stringValue(row.artist));
            setMember(value, "title", stringValue(row.title));
            setMember(value, "count", Value{static_cast<std::uint64_t>(row.count)});
            setMember(value, "synced_at", Value{static_cast<std::uint64_t>(row.syncedAtSecs) * 1000});
            if (!row.mbRecordingId.empty()) setMember(value, "recording_mbid", stringValue(row.mbRecordingId));
            if (const auto recording = match(row.matchedTrackPath, row.mbRecordingId); !recording.empty())
                setMember(value, "recording", stringValue(recording));
            const auto id = backfillId("evidence", Json::array({lineageId, row.artist, row.title,
                row.mbRecordingId, row.syncedAtSecs, row.count}));
            auto evidence = backfillEvidence(id, lineageId, "aggregate-count/1", row.syncedAtSecs, std::move(value));
            batch.push_back({RecordKind::Evidence, encodeRecord(evidence)});
        }
    }
    auto submitted = m_catalogueOwner->appendHistoryObservations(m_alive.token(), std::move(batch),
        [this, reply](CoreResult<HistoryCommit> result) {
            if (result) reply(static_cast<int>(result->insertedObservations), {});
            else {
                historyFailed(result.error().detail);
                reply(0, result.error().detail);
            }
        });
    if (!submitted) reply(0, submitted.error().detail);
}

std::string AppCore::backfillMeta(const std::string &key) const
{
    if (m_delivery) return m_delivery->metaValue(key);
    if (m_listenHistory) return m_listenHistory->metaValue(key);
    return {};
}

void AppCore::setBackfillMeta(const std::string &key, const std::string &value)
{
    if (m_delivery) {
        if (!m_delivery->setMetaValue(key, value)) historyFailed(m_delivery->lastError());
    } else if (m_listenHistory && !m_listenHistory->setMetaValue(key, value)) {
        historyFailed(m_listenHistory->lastError());
    }
}

bool AppCore::canResumeListenBrainzBackfill() const
{
    return !backfillMeta(ScrobbleBackfill::OldestTsMetaKey).empty()
        && backfillMeta(ScrobbleBackfill::CanceledMetaKey).empty();
}

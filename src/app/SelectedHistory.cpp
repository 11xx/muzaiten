#include "app/AppCore.h"

#include "core/JsonQt.h"
#include "core/MediaRef.h"
#include "domain/DomainCoordinator.h"
#include "extensions/ExtensionHost.h"
#include "native/Crypto.h"
#include "native/Json.h"
#include "player/PlayerCore.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "projections/HistoryAffinityProjection.h"

#include "native/ScopeGuard.h"

#include <algorithm>

StoreFile AppCore::legacyHistoryFile() const
{
    return m_selectedHistory ? StoreFile{} : m_stores.history(false);
}

void AppCore::historyFailed(const QString &error)
{
    m_historyStorageFailed = true;
    notice(QStringLiteral("Listening history write failed: %1").arg(error), 15000);
}

void AppCore::recoverScrobbleDelivery()
{
    using namespace muzaiten;
    const auto snapshot = domain::HistoryStore::open(*m_selectedHistory);
    if (!snapshot) {
        historyFailed(QString::fromStdString(snapshot.error().detail));
        return;
    }
    for (;;) {
        const auto staged = m_delivery->staged(128);
        if (staged.isEmpty()) break;
        for (const auto &id : staged) {
            const auto row = snapshot->find(id.toStdString());
            if (!row) {
                historyFailed(QString::fromStdString(row.error().detail));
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
    if (!snapshot) return historyFailed(QString::fromStdString(snapshot.error().detail));
    if (!m_startupListenFrontier) {
        const auto installed = snapshot->installation();
        if (!installed) return historyFailed(QString::fromStdString(installed.error().detail));
        // Only the startup owner has reconciled these receipts with its write
        // witness. Live writes publish their association after acknowledgement.
        m_startupListenFrontier = installed->frontier;
    }
    const auto pending = snapshot->nextNativeListenAssociation(*m_startupListenFrontier);
    if (!pending) return historyFailed(QString::fromStdString(pending.error().detail));
    if (*pending) {
        publishSelectedSessionListen(QString::fromStdString((*pending)->listen), (*pending)->scope, true);
        return;
    }
    for (;;) {
        auto staged = m_delivery->nextSessionListen();
        if (!staged) return historyFailed(staged.error());
        if (!*staged) return;
        const auto &row = **staged;
        const auto accepted = snapshot->hasNativeListenReceipt(row.listen.toStdString());
        if (!accepted) return historyFailed(QString::fromStdString(accepted.error().detail));
        if (!*accepted) {
            if (!m_delivery->retireSessionListen(row.listen)) return historyFailed(m_delivery->lastError());
            continue;
        }
        m_extensions->correlateSessionListen(row.extension, row.session, row.listen, row.recording, row.occurrence, row.connection,
            [this, id = row.listen](bool ok, const QString &problem) {
                if (!ok) return historyFailed(problem);
                if (!m_delivery->retireSessionListen(id)) return historyFailed(m_delivery->lastError());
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

void AppCore::publishSelectedSessionListen(const QString &id, const muzaiten::domain::NativeListenAssociation &scope,
    bool recovering)
{
    using namespace muzaiten::domain;
    ++m_pendingSelectedListens;
    const auto retired = [this, recovering](CoreResult<void> result) {
        if (!result) historyFailed(QString::fromStdString(result.error().detail));
        finishSelectedListen();
        if (result && recovering) recoverSelectedSessionListens();
    };
    m_extensions->correlateSessionListen(QString::fromStdString(scope.extension), QString::fromStdString(scope.session), id,
        QString::fromStdString(scope.recording), QString::fromStdString(scope.occurrence), QString::fromStdString(scope.connection),
        [this, id, retired](bool ok, const QString &problem) {
            if (!ok) {
                historyFailed(problem);
                finishSelectedListen();
                return;
            }
            const auto sent = m_catalogueOwner->submit(m_alive.token(), RetireNativeListenAssociation{id.toStdString()}, retired);
            if (!sent) retired(std::unexpected(sent.error()));
        });
}

void AppCore::recordSelectedListen(const Track &track, qint64 startedAt, const QStringList &owed,
    std::function<void()> accepted)
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;
    if (!m_catalogueOwner) return historyFailed(QStringLiteral("History writer is unavailable"));
    ListenCommand command{TypeId::mint("listen").format(), {}, {}, {}, {}};
    auto at = object();
    setMember(at, "utc", Value{static_cast<std::uint64_t>(startedAt) * 1000});
    setMember(at, "precision", stringValue("second"));
    setMember(at, "anchor", stringValue("start"));
    command.at = encodeRecord(at);
    const auto displayFields = track.persistedDisplayFields(Track::Destination::Private);
    auto display = object();
    setMember(display, "title", stringValue(displayFields.title.toStdString()));
    setMember(display, "artist", stringValue(displayFields.artistName.toStdString()));
    setMember(display, "album", stringValue(displayFields.albumTitle.toStdString()));
    setMember(display, "duration_ms", Value{static_cast<std::uint64_t>(std::max<qint64>(0, displayFields.durationMs))});
    command.display = encodeRecord(display);
    const auto core = CoreStore::open(m_selectedHistory->corePath());
    if (core) {
        const auto held = [&](const QString &candidate, std::string_view kind) {
            if (candidate.isEmpty()) return std::string();
            const auto id = candidate.toStdString();
            const auto row = core->find(id);
            return row && *row && (*row)->kind == kind ? id : std::string();
        };
        if (track.localCatalogue)
            command.recording = held(track.localCatalogue->recording, "recording");
        if (command.recording.empty() && track.hasServiceSource()) {
            const auto routing = m_extensions ? m_extensions->serviceRouting() : ServiceRoutingTable::empty();
            const auto match = resolveExtensionObservation(*core, *routing, track);
            if (match.found())
                command.recording = held(QString::fromStdString(match.recordingId), "recording");
        }
        if (!track.queueOccurrenceId.isEmpty()) {
            const auto id = track.queueOccurrenceId.toStdString();
            if (const auto occurrence = core->holdsOccurrence(id); occurrence && *occurrence)
                command.occurrence = id;
        }
        auto source = object();
        if (track.localFile) {
            if (const auto file = held(track.localFile->id, "file"); !file.empty())
                setMember(source, "file", stringValue(file));
        }
        if (command.recording.empty() && !track.path.isEmpty()) {
            const auto selected = core->ratingSelection(track.path.toStdString());
            if (selected && *selected) {
                command.recording = (*selected)->recording;
                if (get<Value::Map>(&source)->empty())
                    setMember(source, "file", stringValue((*selected)->file));
            }
        }
        if (!track.queueOccurrenceBody.isEmpty() && get<Value::Map>(&source)->empty()) {
            const auto &raw = track.queueOccurrenceBody;
            const auto occurrence = decodeRecord(ByteView(reinterpret_cast<const std::uint8_t *>(raw.constData()), raw.size()));
            if (command.recording.empty())
                command.recording = held(QString::fromStdString(std::string(textMember(occurrence, "recording"))), "recording");
            const auto listing = held(QString::fromStdString(std::string(textMember(occurrence, "bound_to"))), "listing");
            const auto connection = held(QString::fromStdString(std::string(textMember(occurrence, "connection"))), "connection");
            if (!listing.empty() && !connection.empty()) {
                setMember(source, "listing", stringValue(listing));
                setMember(source, "connection", stringValue(connection));
            }
        }
        if (get<Value::Map>(&source)->empty()) {
            const QString activeListing = m_player && !m_player->activeSource().listingId.isEmpty()
                ? m_player->activeSource().listingId : track.extensionListingId;
            if (const auto listing = held(activeListing, "listing"); !listing.empty()) {
                setMember(source, "listing", stringValue(listing));
                QString activeConn = m_player ? m_player->activeSource().connectionId : QString{};
                if (activeConn.isEmpty() && m_extensions) {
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
    command.snapshot = muzaiten::jsonqt::toJsonBytes(ListenHistoryStore::trackSnapshot(track));
    const auto id = QString::fromStdString(command.id);
    if (m_player && m_extensions && track.hasServiceSource()) {
        if (const auto scope = m_player->admittedReportScope(track)) {
            QString extId = m_player->activeSource().extensionId;
            if (extId.isEmpty()) {
                const auto route = m_extensions->serviceRouting()->routeTrack(track);
                if (route.status == ServiceRouteResult::Status::Routed) extId = route.extensionId;
            }
            if (extId.isEmpty()) {
                if (const auto ref = MediaRef::fromUri(track.path)) extId = ref->extensionId;
            }
            if (!extId.isEmpty()) {
                command.association.emplace(extId.toStdString(), scope->sessionId.toStdString(),
                    command.recording, track.queueOccurrenceId.toStdString(), scope->connectionId.toStdString());
            }
        }
    }
    const bool staged = m_delivery->owe({id, startedAt, track}, owed, false) >= 0;
    if (!staged) historyFailed(m_delivery->lastError());
    ++m_pendingSelectedListens;
    const std::string listenFileId = track.localFile ? track.localFile->id.toStdString() : std::string{};
    const std::string listenRecId = !command.recording.empty()
        ? command.recording
        : (track.localCatalogue ? track.localCatalogue->canonicalRecording.toStdString() : std::string{});
    const auto done = [this, id, association = command.association, accepted = std::move(accepted), staged,
                       listenFileId, listenRecId, startedAt](CoreResult<NativeListenOutcome> result) {
        const auto drained = muzaiten::native::makeScopeGuard([this] { finishSelectedListen(); });
        if (!result) {
            // An ambiguous write leaves the private effects for recovery at
            // the next acknowledged History cut.
            historyFailed(QString::fromStdString(result.error().detail));
            return;
        }
        if (m_playingListenId == id) m_acceptedPlayingListenId = id;
        if (association) {
            if (m_player) m_player->attachListenId(QString::fromStdString(association->session), id);
            publishSelectedSessionListen(id, *association);
        }
        if (m_selectedHistory) {
            const QString projPath = muzaiten::projections::historyAffinityProjectionPath(*m_selectedHistory);
            if (const auto delta = muzaiten::projections::HistoryAffinityRegistry::deltaFor(projPath)) {
                delta->recordListen(listenFileId, listenRecId, startedAt, /*isImported=*/false);
            }
        }
        if (staged && !m_delivery->accept(id)) {
            historyFailed(m_delivery->lastError());
            return;
        }
        accepted();
    };
    auto sent = m_catalogueOwner->submit(m_alive.token(), std::move(command), done);
    if (!sent) {
        m_delivery->discard(id);
        done(std::unexpected(sent.error()));
        return;
    }
    m_playingListenId = id;
}

bool AppCore::recordSelectedHistoryEvent(std::string kind, const muzaiten::native::Json &body)
{
    using namespace muzaiten::domain;
    using muzaiten::musicdata::TypeId;
    if (!m_catalogueOwner) return false;
    auto sent = m_catalogueOwner->submit(m_alive.token(), HistoryRuntimeRecord{TypeId::mint("evidence").format(),
        std::move(kind), muzaiten::jsonqt::toJsonBytes(body)}, [this](CoreResult<void> result) {
            if (!result) historyFailed(QString::fromStdString(result.error().detail));
        });
    if (!sent) historyFailed(QString::fromStdString(sent.error().detail));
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
    std::string_view kind, qint64 when, muzaiten::musicdata::Value value)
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

}

void AppCore::publishBackfillPage(const QString &account, ScrobbleBackfill::Observations rows,
    ScrobbleBackfill::PageReply reply)
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;
    if (!m_catalogueOwner || m_shutdownStarted)
        return reply(0, QStringLiteral("History writer is unavailable"));
    const auto core = CoreStore::open(m_selectedHistory->corePath());
    if (!core) return reply(0, QString::fromStdString(core.error().detail));
    const auto installation = core->installation();
    const auto history = HistoryStore::open(*m_selectedHistory);
    if (!installation || !history) return reply(0, QStringLiteral("History installation is unavailable"));
    const auto historyInstallation = history->installation();
    if (!historyInstallation) return reply(0, QString::fromStdString(historyInstallation.error().detail));
    using muzaiten::native::Json;
    namespace jsonqt = muzaiten::jsonqt;
    const auto listener = QString::fromStdString(installation->listener);
    const bool imports = std::holds_alternative<QList<ListenHistoryStore::ImportedListen>>(rows);
    const auto service = imports ? ListenHistoryStore::ListenBrainz : ListenHistoryStore::LastFm;
    const auto lineageId = backfillId("history", Json::array({jsonqt::jstr(listener), jsonqt::jstr(service), jsonqt::jstr(account)}));
    auto lineage = object();
    setMember(lineage, "id", stringValue(lineageId));
    setMember(lineage, "listener", stringValue(installation->listener));
    setMember(lineage, "kind", stringValue("imported"));
    std::vector<CatalogueItem> batch{{RecordKind::History, encodeRecord(lineage)}};
    const auto match = [&core](const QString &path, const QString &mbid) -> std::string {
        if (!mbid.isEmpty()) {
            const auto result = core->identifierLookup("musicbrainz-recording:" + mbid.toStdString());
            if (result && result->state == IdentifierLookupState::Unique)
                return result->matches.front().canonical;
        }
        if (path.isEmpty()) return {};
        const auto selected = core->ratingSelection(path.toStdString());
        return selected && *selected ? (*selected)->recording : std::string();
    };
    if (imports) {
        for (const auto &row : std::get<QList<ListenHistoryStore::ImportedListen>>(rows)) {
            const Json coordinate = Json::array({lineageId, jsonqt::jstr(row.providerRow)});
            const auto id = backfillId("listen", coordinate);
            // An already imported observation retains its original matching
            // decision even if the catalogue has changed since the first read.
            const auto existing = history->find(id);
            if (!existing) return reply(0, QString::fromStdString(existing.error().detail));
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
            setMember(display, "artist", stringValue(row.artist.toStdString()));
            setMember(display, "title", stringValue(row.title.toStdString()));
            setMember(display, "album", stringValue(row.album.toStdString()));
            setMember(listen, "display", std::move(display));
            if (const auto recording = match(row.matchedTrackPath, row.mbRecordingId); !recording.empty())
                setMember(listen, "recording", stringValue(recording));
            batch.push_back({RecordKind::Listen, encodeRecord(listen)});
            const auto providerJson = jsonqt::toJsonBytes(Json{
                {"provider", jsonqt::jstr(service)},
                {"account", jsonqt::jstr(account)},
                {"row", jsonqt::jstr(row.providerRow)},
                {"listened_at", row.listenedAtSecs},
                {"title", jsonqt::jstr(row.title)},
                {"artist", jsonqt::jstr(row.artist)},
                {"album", jsonqt::jstr(row.album)},
                {"recording_mbid", jsonqt::jstr(row.mbRecordingId)},
                {"source_row", jsonqt::parseJsonObject(row.providerEvidence).value_or(Json::object())},
            });
            const Bytes provider(providerJson.cbegin(), providerJson.cend());
            auto evidence = backfillEvidence(backfillId("evidence", coordinate), id, "provider-row/1",
                row.listenedAtSecs, Value{provider});
            batch.push_back({RecordKind::Evidence, encodeRecord(evidence)});
        }
    } else {
        for (const auto &row : std::get<QList<ListenHistoryStore::PlaycountBaseline>>(rows)) {
            auto value = object();
            setMember(value, "source", stringValue(service.toStdString()));
            setMember(value, "artist", stringValue(row.artist.toStdString()));
            setMember(value, "title", stringValue(row.title.toStdString()));
            setMember(value, "count", Value{static_cast<std::uint64_t>(row.count)});
            setMember(value, "synced_at", Value{static_cast<std::uint64_t>(row.syncedAtSecs) * 1000});
            if (!row.mbRecordingId.isEmpty()) setMember(value, "recording_mbid", stringValue(row.mbRecordingId.toStdString()));
            if (const auto recording = match(row.matchedTrackPath, row.mbRecordingId); !recording.empty())
                setMember(value, "recording", stringValue(recording));
            const auto id = backfillId("evidence", Json::array({lineageId, jsonqt::jstr(row.artist), jsonqt::jstr(row.title),
                jsonqt::jstr(row.mbRecordingId), row.syncedAtSecs, row.count}));
            auto evidence = backfillEvidence(id, lineageId, "aggregate-count/1", row.syncedAtSecs, std::move(value));
            batch.push_back({RecordKind::Evidence, encodeRecord(evidence)});
        }
    }
    auto submitted = m_catalogueOwner->appendHistoryObservations(m_alive.token(), std::move(batch),
        [this, reply](CoreResult<HistoryCommit> result) {
            if (result) reply(static_cast<int>(result->insertedObservations), {});
            else {
                const auto error = QString::fromStdString(result.error().detail);
                historyFailed(error);
                reply(0, error);
            }
        });
    if (!submitted) reply(0, QString::fromStdString(submitted.error().detail));
}

QString AppCore::backfillMeta(const QString &key) const
{
    return m_delivery ? m_delivery->metaValue(key) : m_listenHistory ? m_listenHistory->metaValue(key) : QString();
}

void AppCore::setBackfillMeta(const QString &key, const QString &value)
{
    if (m_delivery) {
        if (!m_delivery->setMetaValue(key, value)) historyFailed(m_delivery->lastError());
    } else if (m_listenHistory && !m_listenHistory->setMetaValue(key, value)) {
        historyFailed(m_listenHistory->lastError());
    }
}

bool AppCore::canResumeListenBrainzBackfill() const
{
    return !backfillMeta(ScrobbleBackfill::OldestTsMetaKey).isEmpty()
        && backfillMeta(ScrobbleBackfill::CanceledMetaKey).isEmpty();
}

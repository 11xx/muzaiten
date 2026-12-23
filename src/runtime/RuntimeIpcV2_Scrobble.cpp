#include "runtime/RuntimeIpcV2Internal.h"

namespace {

using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

using muzaiten::runtime_ipc_detail::computeCollectionSlice;
using muzaiten::runtime_ipc_detail::kMaxCollectionLimit;
using muzaiten::runtime_ipc_detail::makeError;
using muzaiten::runtime_ipc_detail::parseClampedInt;
using muzaiten::runtime_ipc_detail::parseVaultBackend;
using muzaiten::runtime_ipc_detail::vaultBackendRpcName;
using muzaiten::runtime_ipc_detail::wipeQString;

constexpr int kDefaultHistoryLimit = 100;

QString scrobbleStorageOutcomeText(ScrobbleSessions::Result result)
{
    using R = ScrobbleSessions::Result;
    switch (result) {
    case R::Ok: return QStringLiteral("Credential available");
    case R::Missing: return QStringLiteral("No credential configured");
    case R::Locked: return QStringLiteral("Credential storage is locked");
    case R::Denied: return QStringLiteral("Credential storage access was denied");
    case R::Unavailable: return QStringLiteral("Credential storage is unavailable");
    case R::Busy: return QStringLiteral("Credential storage is busy");
    case R::Cancelled: return QStringLiteral("The destination or storage changed");
    case R::ReadOnly: return QStringLiteral("Credential storage is read-only");
    case R::Damaged: return QStringLiteral("The credential vault is damaged");
    case R::Unsupported: return QStringLiteral("The credential vault format is unsupported");
    case R::AuthenticationFailed: return QStringLiteral("The vault passphrase was rejected");
    case R::InvalidPassphrase: return QStringLiteral("Invalid passphrase");
    case R::WrongProfile: return QStringLiteral("The vault belongs to a different profile");
    case R::Conflict: return QStringLiteral("The stored values conflict or changed during verification");
    case R::VolatileDestination: return QStringLiteral("Choose a persistent keyring collection");
    }
    return QStringLiteral("Credential storage is unavailable");
}

} // namespace

Json RuntimeIpcV2::handleHistoryList(const Json &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultHistoryLimit, 0, kMaxCollectionLimit);
    const QString filter = jsonqt::qstr(args, "filter").trimmed();
    QStringList destinationIds;
    for (const auto &value : jsonqt::fieldArray(args, "destination_ids")) {
        const QString id = jsonqt::qstrVal(value).trimmed();
        if (!id.isEmpty()) destinationIds.push_back(id);
    }
    if (destinationIds.isEmpty()) {
        const QString id = jsonqt::qstr(args, "destination_id").trimmed();
        if (!id.isEmpty()) destinationIds.push_back(id);
    }

    struct HistoryResult {
        int totalListens = 0;
        QList<ListenHistoryStore::HistoryRow> rows;
    };

    // A destination can scope the displayed delivery state without hiding unowed listens.
    const bool scopeOnly = jsonqt::boolField(args, "delivery_scope_only");
    const QStringList deliveryScope = scopeOnly ? destinationIds : QStringList{};
    if (scopeOnly) destinationIds.clear();
    const bool hasFilter = !filter.isEmpty() || !destinationIds.isEmpty();

    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    const auto alive = m_alive.token();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [filter, destinationIds, offset, limit, hasFilter](LibraryReader::Stores &stores) -> HistoryResult {
            HistoryResult out;
            out.totalListens = stores.totalListens();
            if (out.totalListens <= 0) {
                return out;
            }
            if (!hasFilter) {
                const auto [start, end] = computeCollectionSlice(out.totalListens, offset, limit);
                if (end > start) {
                    out.rows = stores.historyRows(end - start, start);
                }
                return out;
            }
            const QList<ListenHistoryStore::HistoryRow> all = stores.historyRows(0, 0);
            QList<ListenHistoryStore::HistoryRow> filtered;
            std::vector<std::string> destIdsStd;
            destIdsStd.reserve(static_cast<std::size_t>(destinationIds.size()));
            for (const QString &id : destinationIds) destIdsStd.push_back(id.toStdString());
            for (const auto &row : all) {
                if (!destIdsStd.empty()
                    && std::none_of(destIdsStd.cbegin(), destIdsStd.cend(),
                                    [&row](const std::string &id) { return row.owedTo(id); })) {
                    continue;
                }
                if (!filter.isEmpty()
                    && !QString::fromStdString(row.track.title).contains(filter, Qt::CaseInsensitive)
                    && !QString::fromStdString(row.track.artistName).contains(filter, Qt::CaseInsensitive)
                    && !QString::fromStdString(row.track.albumTitle).contains(filter, Qt::CaseInsensitive)) {
                    continue;
                }
                filtered.push_back(row);
            }
            out.totalListens = static_cast<int>(filtered.size());
            const auto [start, end] = computeCollectionSlice(out.totalListens, offset, limit);
            for (int i = start; i < end; ++i) out.rows.push_back(filtered.at(i));
            return out;
        },
        [this, alive, ctx, offset, limit, deliveryScope, reply = std::move(reply)](Async::Result<HistoryResult> res) mutable {
            if (!alive.alive()) return;
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.empty() ? QStringLiteral("History read failed")
                                                          : QString::fromStdString(res.error.message)));
                return;
            }
            Json rowsArr = Json::array();
            for (const auto &r : res.value->rows) {
                Json deliveries = Json::array();
                for (const auto &d : r.deliveries) {
                    const QString qDest = QString::fromStdString(d.destinationId);
                    if (!deliveryScope.isEmpty() && !deliveryScope.contains(qDest)) continue;
                    deliveries.push_back(Json{
                        {"destination_id", d.destinationId},
                        {"sent", d.sent},
                    });
                }
                Json rowObj = {
                    {"id", static_cast<std::int64_t>(r.id)},
                    {"listened_at_secs", static_cast<std::int64_t>(r.listenedAtSecs)},
                    {"time_known", r.timeKnown},
                    {"locally_recorded", r.locallyRecorded},
                    {"track", serializeTrack(r.track)},
                    {"deliveries", std::move(deliveries)},
                };
                if (!r.listenId.empty()) rowObj["listen_id"] = r.listenId;
                rowsArr.push_back(std::move(rowObj));
            }
            const int total = res.value->totalListens;
            const int start = std::clamp(offset, 0, total);
            const int returned = static_cast<int>(rowsArr.size());
            reply(Json{
                {"total_listens", total},
                {"total", total},
                {"offset", start},
                {"limit", limit},
                {"has_more", start + returned < total},
                {"rows", std::move(rowsArr)},
            });
        });
    return Json::object();
}

Json RuntimeIpcV2::handleHistoryStats()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const ScrobbleDestinationSet destinations = m_core.scrobbleDestinations();
    struct StatsOut {
        int totalListens = 0;
        Json destArray = Json::array();
    };
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [destinations](LibraryReader::Stores &stores) -> StatsOut {
            StatsOut out;
            out.totalListens = stores.totalListens();
            for (const ScrobbleDestination &d : destinations.items) {
                const QString qId = QString::fromStdString(d.id);
                out.destArray.push_back(Json{
                    {"id", d.id},
                    {"name", d.name},
                    {"pending", stores.deliveryCount(qId, false)},
                    {"sent", stores.deliveryCount(qId, true)},
                });
            }
            return out;
        },
        [ctx, reply = std::move(reply)](Async::Result<StatsOut> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.empty() ? QStringLiteral("History stats failed")
                                                          : QString::fromStdString(res.error.message)));
                return;
            }
            reply(Json{
                {"total_listens", res.value->totalListens},
                {"destinations", std::move(res.value->destArray)},
            });
        });
    return Json::object();
}

Json RuntimeIpcV2::handleHistoryScrobbleSelected(const Json &args)
{
    const auto invalid = [] {
        return makeError(QStringLiteral("Select local listens and enabled destinations"), QStringLiteral("invalid-request"));
    };
    if (const Json *generation = jsonqt::findField(args, "store_generation")) {
        if (!generation->is_string() || jsonqt::qstrVal(*generation) != m_core.ipcStoreGeneration())
            return makeError(QStringLiteral("History generation changed"), QStringLiteral("wrong-generation"));
    }
    const Json *single = jsonqt::findField(args, "destination_id");
    const Json *many = jsonqt::findField(args, "destination_ids");
    if (single && many) return invalid();
    Json targets = Json::array();
    if (many) {
        if (many->is_array()) targets = *many;
    } else if (single) {
        targets.push_back(*single);
    }
    const auto configured = m_core.scrobbleDestinations();
    QStringList destIds;
    std::vector<std::string> destIdsStd;
    for (const auto &value : targets) {
        const auto id = jsonqt::qstrVal(value);
        const std::string idStd = id.toStdString();
        const auto *dest = configured.find(idStd);
        if (id.isEmpty() || !dest || !dest->enabled || m_core.m_removingScrobblers.contains(id)) return invalid();
        if (!destIds.contains(id)) {
            destIds.append(id);
            destIdsStd.push_back(idStd);
        }
    }
    if (destIds.isEmpty()) return invalid();

    const bool selected = bool(m_core.m_selectedHistory);
    if (jsonqt::hasField(args, selected ? "ids" : "listen_ids")) return invalid();
    const Json ids = jsonqt::fieldArray(args, selected ? "listen_ids" : "ids");
    if (ids.empty()) return invalid();
    if (ids.size() > 5000 || destIds.size() > 50000 / static_cast<int>(ids.size()))
        return makeError(QStringLiteral("Select fewer listens or destinations"), QStringLiteral("invalid-request"));

    // Keep the read and write in this command's scope for replay and effect tracking.
    std::unordered_map<std::string, int> counts;
    int marked;
    if (selected) {
        if (!m_core.m_delivery || m_core.m_deliveryPath.generation != m_core.ipcStoreGeneration().toStdString())
            return makeError(QStringLiteral("Selected delivery store unavailable"));
        QStringList keys;
        QSet<QString> seen;
        for (const auto &value : ids) {
            const QString id = jsonqt::qstrVal(value);
            if (id.isEmpty() || id != id.trimmed()) return invalid();
            if (!seen.contains(id)) {
                keys.append(id);
                seen.insert(id);
            }
        }
        const auto listens = LibraryReader::selectedListens(*m_core.m_selectedHistory, keys);
        if (!listens) return makeError(listens.error());
        std::vector<ScrobbleDeliveryStore::Listen> listensVec(listens->begin(), listens->end());
        marked = m_core.m_delivery->oweSelected(listensVec, destIdsStd, counts);
    } else {
        if (!m_core.m_listenHistory) return makeError(QStringLiteral("Listening history unavailable"));
        std::vector<std::int64_t> rowIds;
        for (const auto &value : ids) {
            const auto id = jsonqt::int64Val(value, -1);
            if (id <= 0) return invalid();
            rowIds.push_back(id);
        }
        std::unordered_map<std::string, std::vector<std::int64_t>> byDest;
        for (const auto &idStd : destIdsStd) byDest.emplace(idStd, rowIds);
        marked = m_core.m_listenHistory->markOwed(byDest, &counts, /*requireAll=*/true);
    }
    if (marked < 0) return makeError(QStringLiteral("Failed to queue selected listens"));
    if (marked > 0) {
        QStringList changed;
        for (const auto &id : destIds) {
            const auto it = counts.find(id.toStdString());
            if (it != counts.end() && it->second > 0) changed.append(id);
        }
        if (!m_core.scrobbleOffline()) uploadScrobbleBacklog(changed);
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("backlog")}, Json{
            {"marked", marked},
        });
    }
    return Json{
        {"marked", marked},
        {"destinations", jsonqt::toJsonStringArray(destIds)},
    };
}

Json RuntimeIpcV2::handleHistoryForgetBehavior(const Json &args)
{
    const QString path = jsonqt::qstr(args, "path").trimmed();
    if (path.isEmpty()) {
        return makeError(QStringLiteral("history-forget-behavior requires \"path\""), QStringLiteral("invalid-request"));
    }
    const bool includeImported = jsonqt::boolField(args, "include_imported", false);
    const int affected = m_core.forgetTrackBehaviorForSong(path, includeImported);
    publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("history")}, Json{
        {"path", jsonqt::jstr(path)},
        {"affected", affected},
    });
    return Json{
        {"path", jsonqt::jstr(path)},
        {"include_imported", includeImported},
        {"affected", affected},
    };
}

Json RuntimeIpcV2::handleScrobblerCredentialAction(const Json &args)
{
    const auto id = jsonqt::qstr(args, "id");
    const auto action = jsonqt::qstr(args, "action");
    const auto destinations = m_core.scrobbleDestinations();
    if (id.isEmpty() || !destinations.find(id.toStdString())) {
        return makeError(QStringLiteral("Scrobbler destination not found"), QStringLiteral("not-found"));
    }
    if (action == QLatin1String("resume")) {
        m_core.retryScrobbleCredential(id);
        return Json{{"id", jsonqt::jstr(id)}, {"retried", true}};
    }
    if (action != QLatin1String("adopt")) {
        return makeError(QStringLiteral("Choose adopt or resume"), QStringLiteral("invalid-request"));
    }
    const auto backend = parseVaultBackend(jsonqt::qstr(args, "backend"));
    if (!backend || *backend == ExtensionSecretBackend::SessionMemory) {
        return makeError(QStringLiteral("Choose keyring or passphrase storage"), QStringLiteral("invalid-request"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    m_core.adoptScrobbleCredential(id, *backend,
        [id, sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply))](ScrobbleSessions::Result result) {
            if (!*sharedReply) return;
            if (result != ScrobbleSessions::Result::Ok) {
                (*sharedReply)(makeError(scrobbleStorageOutcomeText(result), QStringLiteral("credential-storage-error")));
                return;
            }
            (*sharedReply)(Json{{"id", jsonqt::jstr(id)}, {"adopted", true}});
        });
    return Json::object();
}

static QStringList backlogDestinationIds(const Json &args)
{
    const Json *ids = jsonqt::findField(args, "destination_ids");
    const Json *id = jsonqt::findField(args, "id");
    if (!ids) {
        const QString single = id ? jsonqt::qstrVal(*id) : QString{};
        if (single.isEmpty() || single != single.trimmed()) return {};
        return {single};
    }
    if (!ids->is_array() || id != nullptr) return {};
    QStringList result;
    for (const auto &value : *ids) {
        const QString key = jsonqt::qstrVal(value);
        if (!value.is_string() || key != key.trimmed()) return {};
        if (!key.isEmpty() && !result.contains(key)) result.append(key);
    }
    return result;
}

void RuntimeIpcV2::uploadScrobbleBacklog(const QStringList &ids)
{
    const auto destinations = m_core.scrobbleDestinations();
    for (const auto &id : ids) {
        const std::string idStd = id.toStdString();
        const auto *dest = destinations.find(idStd);
        if (!dest || !dest->enabled) continue;
        if (dest->type == ScrobbleDestination::Type::LastFm) {
            if (m_core.m_lastFmScrobbler)
                m_core.m_lastFmScrobbler->post([w = m_core.m_lastFmScrobbler]() { w->uploadBacklog(); });
        } else if (m_core.m_listenBrainzHub) {
            m_core.m_listenBrainzHub->uploadBacklog(idStd);
        }
    }
}

Json RuntimeIpcV2::handleScrobblerRetryPending(const Json &args)
{
    const auto ids = backlogDestinationIds(args);
    if (ids.isEmpty()) {
        return makeError(QStringLiteral("Select a scrobbler destination"), QStringLiteral("invalid-request"));
    }
    if (m_core.scrobbleOffline()) {
        return makeError(QStringLiteral("Turn off Offline mode to retry pending scrobbles"), QStringLiteral("offline"));
    }

    // Validate the complete scope before waking any worker. A disabled server keeps its queue.
    const auto destinations = m_core.scrobbleDestinations();
    QStringList enabled;
    for (const auto &id : ids) {
        const auto *dest = destinations.find(id.toStdString());
        if (!dest || m_core.m_removingScrobblers.contains(id)) {
            return makeError(QStringLiteral("Scrobbler destination unavailable"), QStringLiteral("not-found"));
        }
        if (!dest->enabled) continue;
        const bool lastFm = dest->type == ScrobbleDestination::Type::LastFm;
        if (m_core.m_shutdownStarted || (lastFm ? !m_core.m_lastFmScrobbler : !m_core.m_listenBrainzHub)) {
            return makeError(QStringLiteral("Scrobbler unavailable"), QStringLiteral("busy"));
        }
        enabled.append(id);
    }
    if (enabled.isEmpty()) {
        return makeError(QStringLiteral("Select an enabled scrobbler to retry"), QStringLiteral("disabled"));
    }
    uploadScrobbleBacklog(enabled);
    publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("retry")}, Json{
        {"destinations", jsonqt::toJsonStringArray(enabled)},
    });
    return Json{
        {"retried", true},
        {"destinations", jsonqt::toJsonStringArray(ids)},
        {"enabled_destinations", jsonqt::toJsonStringArray(enabled)},
    };
}

Json RuntimeIpcV2::handleScrobblerClearBacklog(const Json &args)
{
    const auto destIds = backlogDestinationIds(args);
    if (destIds.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-clear-backlog requires at least one destination id"),
                         QStringLiteral("invalid-request"));
    }
    std::vector<std::string> destIdsStd;
    destIdsStd.reserve(static_cast<std::size_t>(destIds.size()));
    for (const auto &id : destIds) destIdsStd.push_back(id.toStdString());
    // History acts on configured rows. Maintenance clients may explicitly clear orphaned obligations.
    if (jsonqt::boolField(args, "require_configured")) {
        const auto destinations = m_core.scrobbleDestinations();
        for (const auto &id : destIds) {
            if (!destinations.find(id.toStdString()) || m_core.m_removingScrobblers.contains(id)) {
                return makeError(QStringLiteral("Scrobbler destination unavailable"), QStringLiteral("not-found"));
            }
        }
    }
    int cleared = 0;
    if (m_core.m_delivery != nullptr) {
        cleared = m_core.m_delivery->clearPending(destIdsStd);
        if (cleared < 0) {
            const auto err = m_core.m_delivery->lastError();
            return makeError(err.empty()
                ? QStringLiteral("Failed to clear pending scrobbles")
                : QString::fromStdString(err));
        }
    } else if (m_core.m_listenHistory != nullptr) {
        cleared = m_core.m_listenHistory->clearPending(destIdsStd);
        if (cleared < 0) {
            const auto err = m_core.m_listenHistory->lastError();
            return makeError(err.empty()
                ? QStringLiteral("Failed to clear pending scrobbles")
                : QString::fromStdString(err));
        }
    } else {
        return makeError(QStringLiteral("Scrobble backlog unavailable"));
    }
    publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("backlog")}, Json{
        {"cleared", cleared},
    });
    return Json{
        {"cleared", cleared},
        {"destinations", jsonqt::toJsonStringArray(destIds)},
    };
}

Json RuntimeIpcV2::backfillStatusJson() const
{
    const AppCore::BackfillStatus bf = m_core.backfillStatus();
    const int imported = bf.storedTotal > 0 ? bf.storedTotal : bf.inserted;
    double progress = 0.0;
    if (bf.totalListens > 0) {
        const double num = static_cast<double>(imported > 0 ? imported : bf.processed);
        progress = std::clamp(num / static_cast<double>(bf.totalListens), 0.0, 1.0);
    }
    return Json{
        {"running", bf.running || m_core.m_backfillCredentialPending},
        {"service", jsonqt::jstr(bf.service)},
        {"progress", progress},
        {"imported", imported},
        {"total", bf.totalListens},
        {"message", jsonqt::jstr(bf.lastMessage)},
        {"can_resume_lb", m_core.canResumeListenBrainzBackfill()},
        // Backwards-compatible fields.
        {"processed", bf.processed},
        {"inserted", bf.inserted},
        {"stored_total", bf.storedTotal},
        {"reached_ts", static_cast<std::int64_t>(bf.reachedTs)},
        {"total_listens", bf.totalListens},
    };
}

QString RuntimeIpcV2::scrobbleDestinationKind(const ScrobbleDestination &d) const
{
    if (d.id == ScrobbleDestinationConfig::lastFmId() || d.type == ScrobbleDestination::Type::LastFm) {
        return QStringLiteral("lastfm");
    }
    if (d.id == ScrobbleDestinationConfig::listenBrainzId()) {
        return QStringLiteral("listenbrainz");
    }
    const QString hint = QString::fromStdString(m_core.scrobbleSettings().setting(
        "scrobble.destination." + d.id + ".kind")).trimmed().toLower();
    if (hint == QLatin1String("maloja") || hint == QLatin1String("listenbrainz") || hint == QLatin1String("custom")) {
        return hint;
    }
    if (QString::fromStdString(d.name).contains(QLatin1String("maloja"), Qt::CaseInsensitive)) {
        return QStringLiteral("maloja");
    }
    return QStringLiteral("custom");
}

QString RuntimeIpcV2::scrobbleDestinationUsername(const ScrobbleDestination &d) const
{
    if (m_core.m_scrobbleSessions != nullptr) {
        const QString acct = QString::fromStdString(m_core.m_scrobbleSessions->status(d.id).account).trimmed();
        if (!acct.isEmpty()) return acct;
    }
    if (d.id == ScrobbleDestinationConfig::lastFmId()) {
        return QString::fromStdString(m_core.scrobbleSettings().setting("lastfm.username")).trimmed();
    }
    if (d.id == ScrobbleDestinationConfig::listenBrainzId()) {
        return QString::fromStdString(m_core.scrobbleSettings().setting("listenbrainz.username")).trimmed();
    }
    return QString::fromStdString(m_core.scrobbleSettings().setting(
        "scrobble.destination." + d.id + ".username")).trimmed();
}

Json RuntimeIpcV2::serializeScrobbleDestination(const ScrobbleDestination &d, int queuedCount, int sentCount,
                                                bool offline) const
{
    ScrobbleSessions::Status sessStatus;
    if (m_core.m_scrobbleSessions != nullptr) {
        sessStatus = m_core.m_scrobbleSessions->status(d.id);
    }
    const bool tokenSet = sessStatus.backend.has_value() || sessStatus.legacyActive || sessStatus.environmentActive;
    const QString kind = scrobbleDestinationKind(d);
    const QString username = scrobbleDestinationUsername(d);
    const QString qId = QString::fromStdString(d.id);
    const QString endpoint = d.type == ScrobbleDestination::Type::LastFm
        ? QStringLiteral("https://ws.audioscrobbler.com/2.0/")
        : QString::fromStdString(d.apiRoot);
    const QString lastError = m_scrobbleLastErrors.value(qId);
    const QString lastTestStatus = m_scrobbleLastTestStatus.value(qId);

    QString statusText;
    if (m_core.m_removingScrobblers.contains(qId)) {
        statusText = QStringLiteral("Removing...");
    } else if (!lastError.isEmpty()) {
        statusText = lastError;
    } else if (!lastTestStatus.isEmpty()) {
        statusText = lastTestStatus;
    } else if (offline) {
        statusText = QStringLiteral("Offline (buffering locally)");
    } else if (!tokenSet) {
        statusText = QStringLiteral("Not authenticated");
    } else if (!d.enabled) {
        statusText = QStringLiteral("Disabled");
    } else if (!username.isEmpty()) {
        statusText = QStringLiteral("Connected as %1").arg(username);
    } else {
        statusText = QStringLiteral("Ready");
    }

    QString storageBackend = QStringLiteral("none");
    if (sessStatus.backend.has_value()) {
        storageBackend = vaultBackendRpcName(*sessStatus.backend);
    } else if (sessStatus.legacyActive) {
        storageBackend = QStringLiteral("legacy");
    } else if (sessStatus.environmentActive) {
        storageBackend = QStringLiteral("environment");
    }

    const bool removing = m_core.m_removingScrobblers.contains(qId);
    const QString health = removing ? QStringLiteral("busy")
        : offline ? QStringLiteral("unanswered")
        : m_scrobbleHealth.value(qId, !lastError.isEmpty() || (d.enabled && !tokenSet)
            ? QStringLiteral("bad") : !lastTestStatus.isEmpty() ? QStringLiteral("good") : QStringLiteral("unknown"));
    return Json{
        {"id", d.id},
        {"health", jsonqt::jstr(health)},
        {"can_adopt", sessStatus.legacyActive && !removing},
        {"can_resume", tokenSet && !removing && (!d.enabled || !lastError.isEmpty())},
        {"kind", jsonqt::jstr(kind)},
        {"type", d.type == ScrobbleDestination::Type::LastFm ? "lastfm" : "listenbrainz"},
        {"name", d.name},
        {"enabled", d.enabled},
        {"authenticated", tokenSet},
        {"token_set", tokenSet},
        {"username", jsonqt::jstr(username)},
        {"endpoint", jsonqt::jstr(endpoint)},
        {"api_root", d.apiRoot},
        {"reserved", d.isReserved()},
        {"status_text", jsonqt::jstr(statusText)},
        {"queued_count", queuedCount},
        {"pending", queuedCount},
        {"sent", sentCount},
        {"last_error", jsonqt::jstr(lastError)},
        {"storage_backend", jsonqt::jstr(storageBackend)},
    };
}

Json RuntimeIpcV2::handleScrobblersStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const bool offline = m_core.scrobbleOffline();
    const ScrobbleDestinationSet destinations = m_core.scrobbleDestinations();
    const Json backfill = backfillStatusJson();

    struct CountsOut {
        QHash<QString, int> pending;
        QHash<QString, int> sent;
    };

    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    const auto alive = m_alive.token();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [destinations](LibraryReader::Stores &stores) -> CountsOut {
            CountsOut out;
            for (const ScrobbleDestination &d : destinations.items) {
                const QString qId = QString::fromStdString(d.id);
                out.pending.insert(qId, stores.deliveryCount(qId, false));
                out.sent.insert(qId, stores.deliveryCount(qId, true));
            }
            return out;
        },
        [this, alive, ctx, offline, destinations, backfill, reply = std::move(reply)](Async::Result<CountsOut> res) mutable {
            if (!alive.alive()) return;
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.empty() ? QStringLiteral("Scrobblers status failed")
                                                          : QString::fromStdString(res.error.message)));
                return;
            }
            Json arr = Json::array();
            for (const ScrobbleDestination &d : destinations.items) {
                const QString qId = QString::fromStdString(d.id);
                arr.push_back(serializeScrobbleDestination(
                    d, res.value->pending.value(qId, 0), res.value->sent.value(qId, 0), offline));
            }
            const ListenTracker::Policy threshold = m_core.scrobbleThreshold();
            reply(Json{
                {"offline", offline},
                {"scrobble_percent", threshold.percent},
                {"scrobble_min_secs", threshold.minSecs},
                {"destinations", std::move(arr)},
                {"backfill", backfill},
            });
        });
    return Json::object();
}

Json RuntimeIpcV2::handleScrobblersSetOffline(const Json &args)
{
    const Json *offlineVal = jsonqt::findField(args, "offline");
    if (!offlineVal || !offlineVal->is_boolean()) {
        return makeError(QStringLiteral("scrobblers-set-offline needs boolean \"offline\""),
                         QStringLiteral("invalid-request"));
    }
    m_core.setScrobbleOffline(offlineVal->get<bool>());
    publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("offline")}, Json{
        {"offline", m_core.scrobbleOffline()},
    });
    return Json{{"offline", m_core.scrobbleOffline()}};
}

Json RuntimeIpcV2::handleScrobblersSetThreshold(const Json &args)
{
    auto parseStrictInt = [&args](std::string_view key, int minVal, int maxVal, int &out) -> bool {
        const Json *value = jsonqt::findField(args, key);
        if (!value || !value->is_number()) return false;
        if (value->is_number_unsigned()) {
            const auto u = value->get<std::uint64_t>();
            if (u > static_cast<std::uint64_t>(maxVal) || static_cast<std::int64_t>(u) < minVal) return false;
            out = static_cast<int>(u);
            return true;
        }
        if (value->is_number_integer()) {
            const auto n = value->get<std::int64_t>();
            if (n < minVal || n > maxVal) return false;
            out = static_cast<int>(n);
            return true;
        }
        const double num = value->get<double>();
        if (!std::isfinite(num) || std::floor(num) != num) return false;
        if (num < static_cast<double>(minVal) || num > static_cast<double>(maxVal)) return false;
        out = static_cast<int>(num);
        return true;
    };

    ListenTracker::Policy policy;
    if (!parseStrictInt("scrobble_percent",
                        ListenTracker::Policy::kMinPercent, ListenTracker::Policy::kMaxPercent,
                        policy.percent)
        || !parseStrictInt("scrobble_min_secs",
                           ListenTracker::Policy::kMinSeconds, ListenTracker::Policy::kMaxSeconds,
                           policy.minSecs)) {
        return makeError(
            QStringLiteral("scrobblers-set-threshold requires integer \"scrobble_percent\" (1 to 100) and \"scrobble_min_secs\" (1 to 3600)"),
            QStringLiteral("invalid-request"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));

    m_core.persistScrobbleThreshold(
        policy, m_alive.token(),
        [this, policy, sharedReply](bool ok, const QString &error) mutable {
            if (!ok) {
                if (*sharedReply) {
                    (*sharedReply)(makeError(
                        error.isEmpty() ? QStringLiteral("Failed to save scrobble threshold settings.") : error,
                        QStringLiteral("storage-error")));
                }
                return;
            }
            publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("threshold")}, Json{
                {"scrobble_percent", policy.percent},
                {"scrobble_min_secs", policy.minSecs},
            });
            if (*sharedReply) {
                (*sharedReply)(Json{
                    {"scrobble_percent", policy.percent},
                    {"scrobble_min_secs", policy.minSecs},
                });
            }
        });
    return Json::object();
}

Json RuntimeIpcV2::handleScrobblerSetEnabled(const Json &args)
{
    const QString id = jsonqt::qstr(args, "id").trimmed();
    const Json *enabledVal = jsonqt::findField(args, "enabled");
    if (id.isEmpty() || !enabledVal || !enabledVal->is_boolean()) {
        return makeError(QStringLiteral("scrobbler-set-enabled requires \"id\" and boolean \"enabled\""),
                         QStringLiteral("invalid-request"));
    }
    auto destinations = m_core.scrobbleDestinations();
    const std::string idStd = id.toStdString();
    if (!destinations.find(idStd)) {
        return makeError(QStringLiteral("Unknown scrobbler destination"), QStringLiteral("not-found"));
    }
    const bool enabled = enabledVal->get<bool>();
    destinations.setEnabled(idStd, enabled);
    m_core.setScrobbleDestinations(destinations);
    if (enabled) {
        m_scrobbleLastErrors.remove(id);
    }
    publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("destination_enabled")}, Json{
        {"id", jsonqt::jstr(id)},
        {"enabled", enabled},
    });
    return Json{
        {"id", jsonqt::jstr(id)},
        {"enabled", enabled},
    };
}

Json RuntimeIpcV2::handleScrobblerAdd(const Json &args)
{
    QString rawToken = jsonqt::qstr(args, "token");
    const auto wipeToken = muzaiten::native::makeScopeGuard([&rawToken] { wipeQString(rawToken); });

    const QString kindRaw = jsonqt::qstr(args, "kind").trimmed().toLower();
    const QString kind = kindRaw.isEmpty() ? QStringLiteral("custom") : kindRaw;
    if (kind == QLatin1String("lastfm")) {
        return makeError(QStringLiteral("Last.fm is a built-in destination; configure it directly instead of adding a new one."),
                         QStringLiteral("invalid-request"));
    }
    if (kind != QLatin1String("listenbrainz") && kind != QLatin1String("maloja") && kind != QLatin1String("custom")) {
        return makeError(QStringLiteral("scrobbler-add \"kind\" must be listenbrainz, maloja, or custom"),
                         QStringLiteral("invalid-request"));
    }

    QString endpointRaw = jsonqt::qstr(args, "endpoint").trimmed();
    if (endpointRaw.isEmpty()) endpointRaw = jsonqt::qstr(args, "api_root").trimmed();
    if (endpointRaw.isEmpty()) endpointRaw = jsonqt::qstr(args, "url").trimmed();
    if (endpointRaw.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-add requires a server \"endpoint\""),
                         QStringLiteral("invalid-request"));
    }

    const ListenBrainzUrl::Normalized normalized = ListenBrainzUrl::normalizeBase(endpointRaw.toStdString());
    if (!normalized.valid) {
        return makeError(normalized.error.empty() ? QStringLiteral("Invalid server endpoint URL")
                                                  : QString::fromStdString(normalized.error),
                         QStringLiteral("invalid-request"));
    }

    std::optional<ExtensionSecretBackend> explicitBackend;
    if (jsonqt::hasField(args, "backend") && !jsonqt::qstr(args, "backend").trimmed().isEmpty()) {
        explicitBackend = parseVaultBackend(jsonqt::qstr(args, "backend"));
        if (!explicitBackend) {
            return makeError(QStringLiteral("Invalid credential storage backend; expected keyring, passphrase, or memory"),
                             QStringLiteral("invalid-request"));
        }
    }

    const QString nameArg = jsonqt::qstr(args, "name").trimmed();
    const QString username = jsonqt::qstr(args, "username").trimmed();
    const bool enabled = jsonqt::boolField(args, "enabled", false);

    ScrobbleDestinationSet minted;
    const std::string idStd = minted.addCustom(nameArg.isEmpty() ? normalized.apiRoot : nameArg.toStdString(), normalized.apiRoot, enabled);
    const ScrobbleDestination *created = minted.find(idStd);
    if (created == nullptr) {
        return makeError(QStringLiteral("Failed to create scrobbler destination"));
    }
    const QString id = QString::fromStdString(idStd);
    const ScrobbleDestination dest = *created;

    m_core.saveScrobbleDestination(dest, /*newDestination=*/true);
    if (kind != QLatin1String("custom")) {
        m_core.scrobbleSettings().setSetting("scrobble.destination." + idStd + ".kind", kind.toStdString());
    }
    if (!username.isEmpty()) {
        m_core.scrobbleSettings().setSetting("scrobble.destination." + idStd + ".username", username.toStdString());
    }

    const QString trimmedToken = rawToken.trimmed();
    QString tokenCopy = trimmedToken;
    const auto wipeCopy = muzaiten::native::makeScopeGuard([&tokenCopy] { wipeQString(tokenCopy); });
    wipeQString(rawToken);

    if (tokenCopy.isEmpty()) {
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("destinations")}, Json{
            {"id", jsonqt::jstr(id)},
        });
        return Json{
            {"id", jsonqt::jstr(id)},
            {"destination", serializeScrobbleDestination(dest, 0, 0, m_core.scrobbleOffline())},
        };
    }

    std::string tokenStd = tokenCopy.toStdString();
    const auto wipeTokenStd = muzaiten::native::makeScopeGuard([&tokenStd] { ExtensionSecrets::wipe(tokenStd); });
    wipeQString(tokenCopy);
    auto secretVal = ScrobbleSessions::secret(std::move(tokenStd));
    if (!secretVal) {
        return makeError(QStringLiteral("Enter a valid single-line token of up to 16 KiB."),
                         QStringLiteral("invalid-request"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    ExtensionSecretBackend chosenBackend = explicitBackend.value_or(
        m_core.m_extensions != nullptr ? m_core.m_extensions->secretStatus().backend : ExtensionSecretBackend::Keyring);
    if (!explicitBackend && chosenBackend == ExtensionSecretBackend::Passphrase
        && !m_core.scrobbleSecrets().vaultState().unlocked) {
        chosenBackend = ExtensionSecretBackend::SessionMemory;
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    const auto alive = m_alive.token();
    auto finishStore = [this, alive, id, dest, sharedReply](ScrobbleSessions::Result result) mutable {
        if (!alive.alive() || !*sharedReply) return;
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("destinations"), QStringLiteral("credentials")}, Json{
            {"id", jsonqt::jstr(id)},
        });
        if (result != ScrobbleSessions::Result::Ok) {
            (*sharedReply)(makeError(scrobbleStorageOutcomeText(result), QStringLiteral("credential-storage-error")));
            return;
        }
        (*sharedReply)(Json{
            {"id", jsonqt::jstr(id)},
            {"destination", serializeScrobbleDestination(dest, 0, 0, m_core.scrobbleOffline())},
        });
    };

    m_core.storeScrobbleCredential(
        id, chosenBackend, secretVal,
        [this, alive, id, explicitBackend, chosenBackend, secretVal, finishStore = std::move(finishStore)](ScrobbleSessions::Result result) mutable {
            if (!alive.alive()) return;
            if (result != ScrobbleSessions::Result::Ok && !explicitBackend
                && chosenBackend != ExtensionSecretBackend::SessionMemory) {
                const ExtensionSecretBackend fallback = m_core.scrobbleSecrets().vaultState().unlocked
                    ? ExtensionSecretBackend::Passphrase
                    : ExtensionSecretBackend::SessionMemory;
                m_core.storeScrobbleCredential(id, fallback, std::move(secretVal), std::move(finishStore));
                return;
            }
            finishStore(result);
        });
    return Json::object();
}

Json RuntimeIpcV2::handleScrobblerRemove(const Json &args)
{
    const QString id = jsonqt::qstr(args, "id").trimmed();
    if (id.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-remove requires \"id\""), QStringLiteral("invalid-request"));
    }
    const auto destinations = m_core.scrobbleDestinations();
    const std::string idStd = id.toStdString();
    const ScrobbleDestination *dest = destinations.find(idStd);
    if (dest == nullptr) {
        return makeError(QStringLiteral("Unknown scrobbler destination"), QStringLiteral("not-found"));
    }
    if (dest->isReserved() || !ScrobbleDestinationConfig::isCustomId(idStd)) {
        return makeError(QStringLiteral("Built-in scrobbler destinations cannot be removed."),
                         QStringLiteral("invalid-request"));
    }
    if (m_core.m_removingScrobblers.contains(id)) {
        return makeError(QStringLiteral("This scrobbler destination is already being removed."),
                         QStringLiteral("busy"));
    }

    auto conn = std::make_shared<muzaiten::native::ScopedConnection>();
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([conn] {
        conn->disconnect();
    }) : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));

    *conn = m_core.scrobbleRemovalChanged.connectScoped(
        m_alive.token(),
        [this, id, idStd, conn, sharedReply](const QString &changedId, ScrobbleRemovalStatus status) mutable {
            if (changedId != id || status.stage == ScrobbleRemovalStatus::Stage::Removing) {
                return;
            }
            conn->disconnect();
            if (!*sharedReply) return;
            if (status.stage == ScrobbleRemovalStatus::Stage::Removed) {
                m_core.scrobbleSettings().removeSetting("scrobble.destination." + idStd + ".kind");
                m_core.scrobbleSettings().removeSetting("scrobble.destination." + idStd + ".username");
                m_scrobbleLastErrors.remove(id);
                m_scrobbleLastTestStatus.remove(id);
                publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("destinations")}, Json{
                    {"id", jsonqt::jstr(id)},
                    {"removed", true},
                });
                (*sharedReply)(Json{
                    {"id", jsonqt::jstr(id)},
                    {"removed", true},
                });
                return;
            }
            QString errMsg = QStringLiteral("Failed to remove scrobbler destination.");
            if (status.stage == ScrobbleRemovalStatus::Stage::CredentialFailed) {
                errMsg = scrobbleStorageOutcomeText(status.credential);
            } else if (status.stage == ScrobbleRemovalStatus::Stage::HistoryFailed
                       || status.stage == ScrobbleRemovalStatus::Stage::HistoryQueueFailed) {
                errMsg = QStringLiteral("Failed to remove scrobbler delivery history.");
            } else if (status.stage == ScrobbleRemovalStatus::Stage::ConfigurationFailed) {
                errMsg = QStringLiteral("Failed to save updated scrobbler configuration.");
            }
            (*sharedReply)(makeError(errMsg));
        });

    m_core.removeScrobbleDestination(id);
    return Json::object();
}

Json RuntimeIpcV2::handleScrobblerCredentialsSet(const Json &args)
{
    QString rawToken = jsonqt::qstr(args, "token");
    QString rawApiKey = jsonqt::qstr(args, "api_key");
    QString rawApiSecret = jsonqt::hasField(args, "api_secret")
        ? jsonqt::qstr(args, "api_secret")
        : jsonqt::qstr(args, "shared_secret");
    const auto wipeAllSecrets = muzaiten::native::makeScopeGuard([&rawToken, &rawApiKey, &rawApiSecret] {
        wipeQString(rawToken);
        wipeQString(rawApiKey);
        wipeQString(rawApiSecret);
    });

    const QString id = jsonqt::qstr(args, "id").trimmed();
    if (id.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-credentials-set requires \"id\""),
                         QStringLiteral("invalid-request"));
    }
    const auto destinations = m_core.scrobbleDestinations();
    const std::string idStd = id.toStdString();
    const ScrobbleDestination *existing = destinations.find(idStd);
    if (existing == nullptr) {
        return makeError(QStringLiteral("Unknown scrobbler destination"), QStringLiteral("not-found"));
    }

    const bool hasUsername = jsonqt::hasField(args, "username");
    const QString username = jsonqt::qstr(args, "username").trimmed();
    const bool hasEndpoint = jsonqt::hasField(args, "endpoint") || jsonqt::hasField(args, "api_root");
    const QString endpointRaw = jsonqt::hasField(args, "endpoint")
        ? jsonqt::qstr(args, "endpoint").trimmed()
        : jsonqt::qstr(args, "api_root").trimmed();
    const bool hasToken = jsonqt::hasField(args, "token");
    const bool clearToken = jsonqt::boolField(args, "clear_token", false)
        || jsonqt::boolField(args, "disconnect", false);
    const bool hasApiKey = jsonqt::hasField(args, "api_key");
    const bool hasApiSecret = jsonqt::hasField(args, "api_secret") || jsonqt::hasField(args, "shared_secret");

    if (idStd == ScrobbleDestinationConfig::lastFmId()) {
        if (hasApiKey) {
            QString k = rawApiKey.trimmed();
            const auto wipeK = muzaiten::native::makeScopeGuard([&k] { wipeQString(k); });
            if (k.isEmpty()) m_core.scrobbleSettings().removeSetting("lastfm.apiKey");
            else m_core.scrobbleSettings().setSetting("lastfm.apiKey", k.toStdString());
        }
        if (hasApiSecret) {
            QString s = rawApiSecret.trimmed();
            const auto wipeS = muzaiten::native::makeScopeGuard([&s] { wipeQString(s); });
            if (s.isEmpty()) m_core.scrobbleSettings().removeSetting("lastfm.sharedSecret");
            else m_core.scrobbleSettings().setSetting("lastfm.sharedSecret", s.toStdString());
        }
        if (hasUsername) {
            if (username.isEmpty()) m_core.scrobbleSettings().removeSetting("lastfm.username");
            else m_core.scrobbleSettings().setSetting("lastfm.username", username.toStdString());
        }
        if (clearToken) {
            auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
            if (!reply) {
                if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
                return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
            }
            const auto alive = m_alive.token();
            m_core.disconnectScrobbleCredential(id, [this, alive, id, reply = std::move(reply)](ScrobbleSessions::Result result) mutable {
                if (!alive.alive()) return;
                if (result != ScrobbleSessions::Result::Ok) {
                    reply(makeError(scrobbleStorageOutcomeText(result)));
                    return;
                }
                publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("credentials")}, Json{{"id", jsonqt::jstr(id)}});
                reply(Json{{"id", jsonqt::jstr(id)}, {"token_set", false}});
            });
            return Json::object();
        }
        if (hasToken && !rawToken.trimmed().isEmpty() && !hasApiKey && !hasApiSecret && !hasUsername) {
            return makeError(QStringLiteral("Last.fm sessions are created via browser authentication (scrobbler-lastfm-auth-begin)."),
                             QStringLiteral("invalid-request"));
        }
        m_core.reconfigureScrobblers();
        m_scrobbleLastErrors.remove(id);
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("credentials")}, Json{{"id", jsonqt::jstr(id)}});
        const auto st = m_core.m_scrobbleSessions->status(idStd);
        const bool tokenSet = st.backend.has_value() || st.legacyActive || st.environmentActive;
        return Json{
            {"id", jsonqt::jstr(id)},
            {"token_set", tokenSet},
        };
    }

    // ListenBrainz / custom destination.
    ScrobbleDestination updated = *existing;
    bool destModified = false;
    if (hasEndpoint) {
        const ListenBrainzUrl::Normalized normalized = ListenBrainzUrl::normalizeBase(endpointRaw.toStdString());
        if (!normalized.valid) {
            return makeError(normalized.error.empty() ? QStringLiteral("Invalid endpoint URL")
                                                      : QString::fromStdString(normalized.error),
                             QStringLiteral("invalid-request"));
        }
        if (updated.isReserved() && normalized.apiRoot != ListenBrainzUrl::officialApiRoot()) {
            return makeError(QStringLiteral("Built-in ListenBrainz endpoint cannot be changed."),
                             QStringLiteral("invalid-request"));
        }
        if (updated.apiRoot != normalized.apiRoot) {
            updated.apiRoot = normalized.apiRoot;
            destModified = true;
        }
    }
    if (jsonqt::hasField(args, "name") && !updated.isReserved()) {
        const std::string newName = jsonqt::qstr(args, "name").trimmed().toStdString();
        if (!newName.empty() && newName != updated.name) {
            updated.name = newName;
            destModified = true;
        }
    }
    if (destModified) {
        m_core.saveScrobbleDestination(updated, /*newDestination=*/false);
    }
    if (hasUsername) {
        const std::string userKey = idStd == ScrobbleDestinationConfig::listenBrainzId()
            ? std::string("listenbrainz.username")
            : "scrobble.destination." + idStd + ".username";
        if (username.isEmpty()) m_core.scrobbleSettings().removeSetting(userKey);
        else m_core.scrobbleSettings().setSetting(userKey, username.toStdString());
    }

    if (clearToken) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        const auto alive = m_alive.token();
        m_core.disconnectScrobbleCredential(id, [this, alive, id, reply = std::move(reply)](ScrobbleSessions::Result result) mutable {
            if (!alive.alive()) return;
            if (result != ScrobbleSessions::Result::Ok) {
                reply(makeError(scrobbleStorageOutcomeText(result)));
                return;
            }
            m_scrobbleLastErrors.remove(id);
            m_scrobbleLastTestStatus.remove(id);
            publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("credentials")}, Json{{"id", jsonqt::jstr(id)}});
            reply(Json{{"id", jsonqt::jstr(id)}, {"token_set", false}});
        });
        return Json::object();
    }

    if (!hasToken) {
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("credentials")}, Json{{"id", jsonqt::jstr(id)}});
        const auto st = m_core.m_scrobbleSessions->status(idStd);
        const bool tokenSet = st.backend.has_value() || st.legacyActive || st.environmentActive;
        return Json{
            {"id", jsonqt::jstr(id)},
            {"token_set", tokenSet},
        };
    }

    std::optional<ExtensionSecretBackend> explicitBackend;
    if (jsonqt::hasField(args, "backend") && !jsonqt::qstr(args, "backend").trimmed().isEmpty()) {
        explicitBackend = parseVaultBackend(jsonqt::qstr(args, "backend"));
        if (!explicitBackend) {
            return makeError(QStringLiteral("Invalid credential storage backend; expected keyring, passphrase, or memory"),
                             QStringLiteral("invalid-request"));
        }
    }

    QString trimmedToken = rawToken.trimmed();
    const auto wipeTrimmed = muzaiten::native::makeScopeGuard([&trimmedToken] { wipeQString(trimmedToken); });
    wipeQString(rawToken);
    std::string tokenStd = trimmedToken.toStdString();
    const auto wipeTokenStd = muzaiten::native::makeScopeGuard([&tokenStd] { ExtensionSecrets::wipe(tokenStd); });
    wipeQString(trimmedToken);
    auto secretVal = ScrobbleSessions::secret(std::move(tokenStd));
    if (!secretVal) {
        return makeError(QStringLiteral("Enter a valid single-line token of up to 16 KiB."),
                         QStringLiteral("invalid-request"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const auto currentStatus = m_core.m_scrobbleSessions->status(idStd);
    ExtensionSecretBackend chosenBackend = explicitBackend.value_or(
        currentStatus.backend.value_or(
            m_core.m_extensions != nullptr ? m_core.m_extensions->secretStatus().backend : ExtensionSecretBackend::Keyring));
    if (!explicitBackend && !currentStatus.backend.has_value()
        && chosenBackend == ExtensionSecretBackend::Passphrase
        && !m_core.scrobbleSecrets().vaultState().unlocked) {
        chosenBackend = ExtensionSecretBackend::SessionMemory;
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    const auto alive = m_alive.token();
    auto finishStore = [this, alive, id, sharedReply](ExtensionSecretBackend usedBackend, ScrobbleSessions::Result result) mutable {
        if (!alive.alive() || !*sharedReply) return;
        if (result != ScrobbleSessions::Result::Ok) {
            (*sharedReply)(makeError(scrobbleStorageOutcomeText(result), QStringLiteral("credential-storage-error")));
            return;
        }
        m_scrobbleLastErrors.remove(id);
        m_scrobbleLastTestStatus.remove(id);
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("credentials")}, Json{{"id", jsonqt::jstr(id)}});
        (*sharedReply)(Json{
            {"id", jsonqt::jstr(id)},
            {"token_set", true},
            {"storage_backend", jsonqt::jstr(vaultBackendRpcName(usedBackend))},
        });
    };

    m_core.storeScrobbleCredential(
        id, chosenBackend, secretVal,
        [this, alive, id, explicitBackend, chosenBackend, secretVal, finishStore = std::move(finishStore)](ScrobbleSessions::Result result) mutable {
            if (!alive.alive()) return;
            if (result != ScrobbleSessions::Result::Ok && !explicitBackend
                && chosenBackend != ExtensionSecretBackend::SessionMemory) {
                const ExtensionSecretBackend fallback = m_core.scrobbleSecrets().vaultState().unlocked
                    ? ExtensionSecretBackend::Passphrase
                    : ExtensionSecretBackend::SessionMemory;
                m_core.storeScrobbleCredential(id, fallback, std::move(secretVal),
                    [fallback, finishStore = std::move(finishStore)](ScrobbleSessions::Result fallbackResult) mutable {
                        finishStore(fallback, fallbackResult);
                    });
                return;
            }
            finishStore(chosenBackend, result);
        });
    return Json::object();
}

Json RuntimeIpcV2::handleScrobblerTest(const Json &args)
{
    const QString id = jsonqt::qstr(args, "id").trimmed();
    if (id.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-test requires \"id\""), QStringLiteral("invalid-request"));
    }
    const auto destinations = m_core.scrobbleDestinations();
    const std::string idStd = id.toStdString();
    const ScrobbleDestination *dest = destinations.find(idStd);
    if (dest == nullptr) {
        return makeError(QStringLiteral("Unknown scrobbler destination"), QStringLiteral("not-found"));
    }

    if (dest->type == ScrobbleDestination::Type::LastFm) {
        const auto [key, secret] = m_core.resolvedLastFmCredentials();
        if (key.isEmpty() || secret.isEmpty()) {
            const QString msg = QStringLiteral("Last.fm API key and shared secret are not configured.");
            m_scrobbleLastErrors.insert(id, msg);
            return Json{
                {"id", jsonqt::jstr(id)},
                {"passed", false},
                {"message", jsonqt::jstr(msg)},
            };
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        const auto alive = m_alive.token();
        m_core.scrobbleCredentialStatus(id, [this, alive, id, reply = std::move(reply)](ScrobbleSessions::Status st) mutable {
            if (!alive.alive()) return;
            const bool ok = st.result == ScrobbleSessions::Result::Ok;
            const QString acct = QString::fromStdString(st.account).trimmed();
            const QString username = !acct.isEmpty()
                ? acct
                : QString::fromStdString(m_core.scrobbleSettings().setting("lastfm.username")).trimmed();
            QString msg;
            if (ok) {
                msg = username.isEmpty()
                    ? QStringLiteral("Last.fm credentials are configured.")
                    : QStringLiteral("Connected as %1").arg(username);
                m_scrobbleLastErrors.remove(id);
                m_scrobbleLastTestStatus.insert(id, msg);
            } else {
                msg = QStringLiteral("Last.fm is not authenticated. Sign in with Last.fm first.");
                m_scrobbleLastErrors.insert(id, msg);
            }
            publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("test")}, Json{{"id", jsonqt::jstr(id)}});
            reply(Json{
                {"id", jsonqt::jstr(id)},
                {"passed", ok},
                {"username", jsonqt::jstr(username)},
                {"message", jsonqt::jstr(msg)},
            });
        });
        return Json::object();
    }

    if (dest->apiRoot.empty()) {
        const QString msg = QStringLiteral("Server endpoint URL is required.");
        m_scrobbleLastErrors.insert(id, msg);
        return Json{
            {"id", jsonqt::jstr(id)},
            {"passed", false},
            {"message", jsonqt::jstr(msg)},
        };
    }

    const auto sessStatus = m_core.m_scrobbleSessions->status(idStd);
    const bool hasCredential = sessStatus.backend.has_value() || sessStatus.legacyActive || sessStatus.environmentActive;
    if (!hasCredential) {
        const QString msg = QStringLiteral("No token configured for this destination.");
        m_scrobbleLastErrors.insert(id, msg);
        return Json{
            {"id", jsonqt::jstr(id)},
            {"passed", false},
            {"message", jsonqt::jstr(msg)},
        };
    }

    if (m_core.scrobbleOffline()) {
        const QString msg = QStringLiteral("Scrobbling is in offline mode. Disable offline mode to test the connection.");
        return Json{
            {"id", jsonqt::jstr(id)},
            {"passed", false},
            {"message", jsonqt::jstr(msg)},
        };
    }

    if (m_core.m_listenBrainzHub == nullptr) {
        return makeError(QStringLiteral("ListenBrainz service is unavailable"), QStringLiteral("unavailable"));
    }

    const quint64 reqId = ++m_nextScrobbleTestId;
    auto conn = std::make_shared<muzaiten::native::ScopedConnection>();
    auto timer = std::make_shared<muzaiten::native::NativeTimer>(*m_loop);
    timer->setSingleShot(true);
    auto doneFlag = std::make_shared<bool>(false);

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([conn, timer, doneFlag] {
        *doneFlag = true;
        conn->disconnect();
        timer->stop();
    }) : IpcServer::Reply{};
    if (!reply) {
        timer->stop();
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));

    *conn = m_core.m_listenBrainzHub->tokenValidated.connectScoped(
        m_alive.token(),
        [this, id, idStd, reqId, conn, timer, doneFlag, sharedReply](
            const std::string &destId, std::uint64_t ansId, const ScrobbleTestResult &result) mutable {
            if (*doneFlag || destId != idStd || ansId != reqId) return;
            *doneFlag = true;
            conn->disconnect();
            timer->stop();

            bool passed = false;
            QString msg;
            const QString userName = QString::fromStdString(result.userName);
            const QString resErr = QString::fromStdString(result.error);
            switch (result.outcome) {
            case ScrobbleTestResult::Outcome::Accepted:
                passed = true;
                msg = userName.isEmpty()
                    ? QStringLiteral("Credential accepted.")
                    : QStringLiteral("Connected as %1").arg(userName);
                m_scrobbleLastErrors.remove(id);
                m_scrobbleLastTestStatus.insert(id, msg);
                if (!userName.trimmed().isEmpty()) {
                    const std::string userKey = idStd == ScrobbleDestinationConfig::listenBrainzId()
                        ? std::string("listenbrainz.username")
                        : "scrobble.destination." + idStd + ".username";
                    m_core.scrobbleSettings().setSetting(userKey, userName.trimmed().toStdString());
                }
                break;
            case ScrobbleTestResult::Outcome::Rejected:
                msg = QStringLiteral("Token rejected by server.");
                m_scrobbleLastErrors.insert(id, msg);
                break;
            case ScrobbleTestResult::Outcome::StorageUnavailable:
                msg = resErr.isEmpty()
                    ? QStringLiteral("Credential storage is unavailable.")
                    : resErr;
                m_scrobbleLastErrors.insert(id, msg);
                break;
            case ScrobbleTestResult::Outcome::Unanswered:
                msg = resErr.isEmpty()
                    ? QStringLiteral("No answer from server.")
                    : resErr;
                m_scrobbleLastErrors.insert(id, msg);
                break;
            }
            m_scrobbleHealth.insert(id, passed ? QStringLiteral("good")
                : result.outcome == ScrobbleTestResult::Outcome::Unanswered
                ? QStringLiteral("unanswered") : QStringLiteral("bad"));
            publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("test")}, Json{{"id", jsonqt::jstr(id)}});
            if (*sharedReply) {
                (*sharedReply)(Json{
                    {"id", jsonqt::jstr(id)},
                    {"passed", passed},
                    {"username", result.userName},
                    {"message", jsonqt::jstr(msg)},
                });
            }
        });

    const auto alive = m_alive.token();
    timer->onTimeout([this, alive, id, conn, timer, doneFlag, sharedReply]() mutable {
        if (!alive.alive() || *doneFlag) return;
        *doneFlag = true;
        conn->disconnect();
        timer->stop();
        const QString msg = QStringLiteral("Timed out waiting for scrobbler test response.");
        m_scrobbleHealth.insert(id, QStringLiteral("unanswered"));
        m_scrobbleLastErrors.insert(id, msg);
        if (*sharedReply) {
            (*sharedReply)(Json{
                {"id", jsonqt::jstr(id)},
                {"passed", false},
                {"message", jsonqt::jstr(msg)},
            });
        }
    });
    timer->start(15'000);

    m_core.testScrobbleCredential(id, reqId, QString::fromStdString(dest->apiRoot));
    return Json::object();
}

Json RuntimeIpcV2::handleScrobblerLastFmAuthBegin(const Json &args)
{
    const auto [apiKey, apiSecret] = m_core.resolvedLastFmCredentials();
    if (apiKey.isEmpty() || apiSecret.isEmpty()) {
        const QString msg = QStringLiteral("Last.fm API key and shared secret are not configured.");
        return Json{
            {"error", jsonqt::jstr(msg)},
            {"code", "not-configured"},
            {"message", jsonqt::jstr(msg)},
        };
    }

    std::optional<ExtensionSecretBackend> explicitBackend;
    if (jsonqt::hasField(args, "backend") && !jsonqt::qstr(args, "backend").trimmed().isEmpty()) {
        explicitBackend = parseVaultBackend(jsonqt::qstr(args, "backend"));
        if (!explicitBackend) {
            return makeError(QStringLiteral("Invalid credential storage backend; expected keyring, passphrase, or memory"),
                             QStringLiteral("invalid-request"));
        }
    }
    ExtensionSecretBackend backend = explicitBackend.value_or(
        m_core.m_extensions != nullptr ? m_core.m_extensions->secretStatus().backend : ExtensionSecretBackend::Keyring);
    if (!explicitBackend && backend == ExtensionSecretBackend::Passphrase
        && !m_core.scrobbleSecrets().vaultState().unlocked) {
        backend = ExtensionSecretBackend::SessionMemory;
    }

    if (m_supersedeLastFmAuth) {
        auto supersede = std::exchange(m_supersedeLastFmAuth, {});
        supersede();
    }

    auto urlConn = std::make_shared<muzaiten::native::ScopedConnection>();
    auto failConn = std::make_shared<muzaiten::native::ScopedConnection>();
    auto timer = std::make_shared<muzaiten::native::NativeTimer>(*m_loop);
    timer->setSingleShot(true);
    auto doneFlag = std::make_shared<bool>(false);

    const auto alive = m_alive.token();
    auto cleanup = [this, alive, urlConn, failConn, timer] {
        urlConn->disconnect();
        failConn->disconnect();
        timer->stop();
        if (alive.alive()) {
            m_supersedeLastFmAuth = {};
        }
    };

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferAuthUrlReply([doneFlag, cleanup] {
        *doneFlag = true;
        cleanup();
    }) : IpcServer::Reply{};
    if (!reply) {
        timer->stop();
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));

    m_supersedeLastFmAuth = [doneFlag, cleanup, sharedReply]() mutable {
        if (*doneFlag) return;
        *doneFlag = true;
        cleanup();
        if (*sharedReply) {
            const QString msg = QStringLiteral("Superseded by a newer Last.fm authentication request.");
            (*sharedReply)(Json{
                {"error", jsonqt::jstr(msg)},
                {"code", "superseded"},
                {"message", jsonqt::jstr(msg)},
            });
        }
    };

    *urlConn = m_core.lastFmAuthenticationUrlReady.connectScoped(
        alive,
        [doneFlag, cleanup, sharedReply](const QString &url) mutable {
            if (*doneFlag) return;
            *doneFlag = true;
            cleanup();
            if (*sharedReply) {
                (*sharedReply)(Json{
                    {"url", jsonqt::jstr(url)},
                    {"message", "Open the authorization URL in your browser to complete Last.fm sign-in."},
                });
            }
        });

    *failConn = m_core.lastFmAuthenticationFailed.connectScoped(
        alive,
        [doneFlag, cleanup, sharedReply](const QString &message) mutable {
            if (*doneFlag) return;
            *doneFlag = true;
            cleanup();
            if (*sharedReply) {
                const QString msg = message.isEmpty()
                    ? QStringLiteral("Last.fm authentication failed.")
                    : message;
                (*sharedReply)(Json{
                    {"error", jsonqt::jstr(msg)},
                    {"code", "auth-failed"},
                    {"message", jsonqt::jstr(msg)},
                });
            }
        });

    timer->onTimeout([alive, doneFlag, cleanup, sharedReply]() mutable {
        if (!alive.alive() || *doneFlag) return;
        *doneFlag = true;
        cleanup();
        if (*sharedReply) {
            const QString msg = QStringLiteral("Timed out waiting for Last.fm authorization URL.");
            (*sharedReply)(Json{
                {"error", jsonqt::jstr(msg)},
                {"code", "timeout"},
                {"message", jsonqt::jstr(msg)},
            });
        }
    });
    timer->start(15'000);

    m_core.startLastFmAuthentication(backend);
    return Json::object();
}

Json RuntimeIpcV2::handleScrobblerBackfillStart(const Json &args)
{
    const QString service = jsonqt::qstr(args, "service").trimmed().toLower();
    if (service.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-backfill-start requires \"service\" (listenbrainz or lastfm)"),
                         QStringLiteral("invalid-request"));
    }
    const QString result = m_core.startBackfill(service);
    if (result == QLatin1String("unknown-service")) {
        return makeError(QStringLiteral("Unknown backfill service; expected listenbrainz or lastfm"),
                         QStringLiteral("invalid-request"));
    }
    return Json{
        {"service", jsonqt::jstr(service)},
        {"result", jsonqt::jstr(result)},
        {"backfill", backfillStatusJson()},
    };
}

Json RuntimeIpcV2::handleScrobblerBackfillCancel()
{
    m_core.cancelBackfill();
    return Json{
        {"canceled", true},
        {"backfill", backfillStatusJson()},
    };
}

Json RuntimeIpcV2::handleScrobblerBackfillReset(const Json &args)
{
    const QString service = jsonqt::qstr(args, "service").trimmed().toLower();
    if (service.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-backfill-reset requires \"service\" (listenbrainz or lastfm)"),
                         QStringLiteral("invalid-request"));
    }
    const QString result = m_core.resetBackfill(service);
    if (result == QLatin1String("unknown-service")) {
        return makeError(QStringLiteral("Unknown backfill service; expected listenbrainz or lastfm"),
                         QStringLiteral("invalid-request"));
    }
    if (result == QLatin1String("already-running")) {
        return makeError(QStringLiteral("Cannot reset while a backfill is running; cancel it first."),
                         QStringLiteral("busy"));
    }
    if (result == QLatin1String("history-unavailable")) {
        return makeError(QStringLiteral("Listen history store is unavailable."), QStringLiteral("unavailable"));
    }
    return Json{
        {"service", jsonqt::jstr(service)},
        {"result", jsonqt::jstr(result)},
        {"backfill", backfillStatusJson()},
    };
}

// ============================================================================
// 8. Rating / Preference / Flags
// ============================================================================


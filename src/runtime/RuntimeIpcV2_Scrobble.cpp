#include "runtime/RuntimeIpcV2Internal.h"

namespace {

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

QJsonObject RuntimeIpcV2::handleHistoryList(const QJsonObject &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultHistoryLimit, 0, kMaxCollectionLimit);
    const QString filter = args.value(QStringLiteral("filter")).toString().trimmed();
    QStringList destinationIds;
    for (const auto &value : args.value(QStringLiteral("destination_ids")).toArray()) {
        const QString id = value.toString().trimmed();
        if (!id.isEmpty()) destinationIds.push_back(id);
    }
    if (destinationIds.isEmpty()) {
        const QString id = args.value(QStringLiteral("destination_id")).toString().trimmed();
        if (!id.isEmpty()) destinationIds.push_back(id);
    }

    struct HistoryResult {
        int totalListens = 0;
        QList<ListenHistoryStore::HistoryRow> rows;
    };

    // A destination can scope the displayed delivery state without hiding unowed listens.
    const bool scopeOnly = args.value(QStringLiteral("delivery_scope_only")).toBool();
    const QStringList deliveryScope = scopeOnly ? destinationIds : QStringList{};
    if (scopeOnly) destinationIds.clear();
    const bool hasFilter = !filter.isEmpty() || !destinationIds.isEmpty();

    auto *ctx = new QObject(this);
    ensureLibraryReader()->read(
        ctx, 1,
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
            for (const auto &row : all) {
                if (!destinationIds.isEmpty()
                    && std::none_of(destinationIds.cbegin(), destinationIds.cend(),
                                    [&row](const QString &id) { return row.owedTo(id); })) {
                    continue;
                }
                if (!filter.isEmpty()
                    && !row.track.title.contains(filter, Qt::CaseInsensitive)
                    && !row.track.artistName.contains(filter, Qt::CaseInsensitive)
                    && !row.track.albumTitle.contains(filter, Qt::CaseInsensitive)) {
                    continue;
                }
                filtered.push_back(row);
            }
            out.totalListens = static_cast<int>(filtered.size());
            const auto [start, end] = computeCollectionSlice(out.totalListens, offset, limit);
            for (int i = start; i < end; ++i) out.rows.push_back(filtered.at(i));
            return out;
        },
        [this, ctx, offset, limit, deliveryScope, reply = std::move(reply)](Async::Result<HistoryResult> res) mutable {
            ctx->deleteLater();
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty() ? QStringLiteral("History read failed") : res.error.message));
                return;
            }
            QJsonArray rowsArr;
            for (const auto &r : res.value->rows) {
                QJsonArray deliveries;
                for (const auto &d : r.deliveries) {
                    if (!deliveryScope.isEmpty() && !deliveryScope.contains(d.destinationId)) continue;
                    deliveries.append(QJsonObject{
                        {QStringLiteral("destination_id"), d.destinationId},
                        {QStringLiteral("sent"), d.sent},
                    });
                }
                QJsonObject rowObj{
                    {QStringLiteral("id"), r.id},
                    {QStringLiteral("listened_at_secs"), r.listenedAtSecs},
                    {QStringLiteral("time_known"), r.timeKnown},
                    {QStringLiteral("locally_recorded"), r.locallyRecorded},
                    {QStringLiteral("track"), serializeTrack(r.track)},
                    {QStringLiteral("deliveries"), deliveries},
                };
                if (!r.listenId.isEmpty()) rowObj.insert(QStringLiteral("listen_id"), r.listenId);
                rowsArr.append(std::move(rowObj));
            }
            const int total = res.value->totalListens;
            const int start = std::clamp(offset, 0, total);
            const int returned = static_cast<int>(rowsArr.size());
            reply({
                {QStringLiteral("total_listens"), total},
                {QStringLiteral("total"), total},
                {QStringLiteral("offset"), start},
                {QStringLiteral("limit"), limit},
                {QStringLiteral("has_more"), start + returned < total},
                {QStringLiteral("rows"), rowsArr},
            });
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleHistoryStats()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const ScrobbleDestinationSet destinations = m_core.scrobbleDestinations();
    struct StatsOut {
        int totalListens = 0;
        QJsonArray destArray;
    };
    auto *ctx = new QObject(this);
    ensureLibraryReader()->read(
        ctx, 1,
        [destinations](LibraryReader::Stores &stores) -> StatsOut {
            StatsOut out;
            out.totalListens = stores.totalListens();
            for (const ScrobbleDestination &d : destinations.items) {
                out.destArray.append(QJsonObject{
                    {QStringLiteral("id"), d.id},
                    {QStringLiteral("name"), d.name},
                    {QStringLiteral("pending"), stores.deliveryCount(d.id, false)},
                    {QStringLiteral("sent"), stores.deliveryCount(d.id, true)},
                });
            }
            return out;
        },
        [ctx, reply = std::move(reply)](Async::Result<StatsOut> res) mutable {
            ctx->deleteLater();
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty() ? QStringLiteral("History stats failed") : res.error.message));
                return;
            }
            reply({
                {QStringLiteral("total_listens"), res.value->totalListens},
                {QStringLiteral("destinations"), res.value->destArray},
            });
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleHistoryScrobbleSelected(const QJsonObject &args)
{
    const auto invalid = [] {
        return makeError(QStringLiteral("Select local listens and enabled destinations"), QStringLiteral("invalid-request"));
    };
    const auto generation = args.value(QStringLiteral("store_generation"));
    if (!generation.isUndefined() && (!generation.isString() || generation.toString() != m_core.ipcStoreGeneration()))
        return makeError(QStringLiteral("History generation changed"), QStringLiteral("wrong-generation"));
    const auto single = args.value(QStringLiteral("destination_id"));
    const auto many = args.value(QStringLiteral("destination_ids"));
    if (!single.isUndefined() && !many.isUndefined()) return invalid();
    const auto targets = many.isUndefined() ? QJsonArray{single} : many.toArray();
    const auto configured = m_core.scrobbleDestinations();
    QStringList destIds;
    for (const auto &value : targets) {
        const auto id = value.toString();
        const auto *dest = configured.find(id);
        if (id.isEmpty() || !dest || !dest->enabled || m_core.m_removingScrobblers.contains(id)) return invalid();
        if (!destIds.contains(id)) destIds.append(id);
    }
    if (destIds.isEmpty()) return invalid();

    const bool selected = bool(m_core.m_selectedHistory);
    if (args.contains(selected ? QStringLiteral("ids") : QStringLiteral("listen_ids"))) return invalid();
    const auto ids = args.value(selected ? QStringLiteral("listen_ids") : QStringLiteral("ids")).toArray();
    if (ids.isEmpty()) return invalid();
    if (ids.size() > 5000 || destIds.size() > 50000 / ids.size())
        return makeError(QStringLiteral("Select fewer listens or destinations"), QStringLiteral("invalid-request"));

    // Keep the read and write in this command's scope for replay and effect tracking.
    QHash<QString, int> counts;
    int marked;
    if (selected) {
        if (!m_core.m_delivery || m_core.m_deliveryPath.generation != m_core.ipcStoreGeneration())
            return makeError(QStringLiteral("Selected delivery store unavailable"));
        QStringList keys;
        QSet<QString> seen;
        for (const auto &value : ids) {
            const QString id = value.toString();
            if (id.isEmpty() || id != id.trimmed()) return invalid();
            if (!seen.contains(id)) {
                keys.append(id);
                seen.insert(id);
            }
        }
        const auto listens = LibraryReader::selectedListens(*m_core.m_selectedHistory, keys);
        if (!listens) return makeError(listens.error());
        marked = m_core.m_delivery->oweSelected(*listens, destIds, counts);
    } else {
        if (!m_core.m_listenHistory) return makeError(QStringLiteral("Listening history unavailable"));
        QList<qint64> rowIds;
        for (const auto &value : ids) {
            const auto id = value.toInteger(-1);
            if (id <= 0) return invalid();
            rowIds.append(id);
        }
        QHash<QString, QList<qint64>> byDest;
        for (const auto &id : destIds) byDest.insert(id, rowIds);
        marked = m_core.m_listenHistory->markOwed(byDest, &counts, /*requireAll=*/true);
    }
    if (marked < 0) return makeError(QStringLiteral("Failed to queue selected listens"));
    if (marked > 0) {
        QStringList changed;
        for (const auto &id : destIds)
            if (counts.value(id) > 0) changed.append(id);
        if (!m_core.scrobbleOffline()) uploadScrobbleBacklog(changed);
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("backlog")}, {
            {QStringLiteral("marked"), marked},
        });
    }
    return {
        {QStringLiteral("marked"), marked},
        {QStringLiteral("destinations"), QJsonArray::fromStringList(destIds)},
    };
}

QJsonObject RuntimeIpcV2::handleHistoryForgetBehavior(const QJsonObject &args)
{
    const QString path = args.value(QStringLiteral("path")).toString().trimmed();
    if (path.isEmpty()) {
        return makeError(QStringLiteral("history-forget-behavior requires \"path\""), QStringLiteral("invalid-request"));
    }
    const bool includeImported = args.value(QStringLiteral("include_imported")).toBool(false);
    const int affected = m_core.forgetTrackBehaviorForSong(path, includeImported);
    publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("history")}, {
        {QStringLiteral("path"), path},
        {QStringLiteral("affected"), affected},
    });
    return {
        {QStringLiteral("path"), path},
        {QStringLiteral("include_imported"), includeImported},
        {QStringLiteral("affected"), affected},
    };
}

QJsonObject RuntimeIpcV2::handleScrobblerCredentialAction(const QJsonObject &args)
{
    const auto id = args.value(QStringLiteral("id")).toString();
    const auto action = args.value(QStringLiteral("action")).toString();
    const auto destinations = m_core.scrobbleDestinations();
    if (id.isEmpty() || !destinations.find(id)) {
        return makeError(QStringLiteral("Scrobbler destination not found"), QStringLiteral("not-found"));
    }
    if (action == QLatin1String("resume")) {
        m_core.retryScrobbleCredential(id);
        return {{QStringLiteral("id"), id}, {QStringLiteral("retried"), true}};
    }
    if (action != QLatin1String("adopt")) {
        return makeError(QStringLiteral("Choose adopt or resume"), QStringLiteral("invalid-request"));
    }
    const auto backend = parseVaultBackend(args.value(QStringLiteral("backend")).toString());
    if (!backend || *backend == ExtensionSecretBackend::SessionMemory) {
        return makeError(QStringLiteral("Choose keyring or passphrase storage"), QStringLiteral("invalid-request"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    m_core.adoptScrobbleCredential(id, *backend,
        [id, sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply))](ScrobbleSessions::Result result) {
            if (!*sharedReply) return;
            if (result != ScrobbleSessions::Result::Ok) {
                (*sharedReply)(makeError(scrobbleStorageOutcomeText(result), QStringLiteral("credential-storage-error")));
                return;
            }
            (*sharedReply)({{QStringLiteral("id"), id}, {QStringLiteral("adopted"), true}});
        });
    return {};
}

static QStringList backlogDestinationIds(const QJsonObject &args)
{
    const auto ids = args.value(QStringLiteral("destination_ids"));
    const auto id = args.value(QStringLiteral("id"));
    if (ids.isUndefined()) {
        const QString single = id.toString();
        if (single.isEmpty() || single != single.trimmed()) return {};
        return {single};
    }
    if (!ids.isArray() || !id.isUndefined()) return {};
    QStringList result;
    for (const auto &value : ids.toArray()) {
        const QString key = value.toString();
        if (!value.isString() || key != key.trimmed()) return {};
        if (!key.isEmpty() && !result.contains(key)) result.append(key);
    }
    return result;
}

void RuntimeIpcV2::uploadScrobbleBacklog(const QStringList &ids)
{
    const auto destinations = m_core.scrobbleDestinations();
    for (const auto &id : ids) {
        const auto *dest = destinations.find(id);
        if (!dest || !dest->enabled) continue;
        if (dest->type == ScrobbleDestination::Type::LastFm) {
            if (m_core.m_lastFmScrobbler)
                QMetaObject::invokeMethod(m_core.m_lastFmScrobbler, &LastFmScrobbler::uploadBacklog, Qt::QueuedConnection);
        } else if (m_core.m_listenBrainzHub) {
            m_core.m_listenBrainzHub->uploadBacklog(id);
        }
    }
}

QJsonObject RuntimeIpcV2::handleScrobblerRetryPending(const QJsonObject &args)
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
        const auto *dest = destinations.find(id);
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
    publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("retry")}, {
        {QStringLiteral("destinations"), QJsonArray::fromStringList(enabled)},
    });
    return {
        {QStringLiteral("retried"), true},
        {QStringLiteral("destinations"), QJsonArray::fromStringList(ids)},
        {QStringLiteral("enabled_destinations"), QJsonArray::fromStringList(enabled)},
    };
}

QJsonObject RuntimeIpcV2::handleScrobblerClearBacklog(const QJsonObject &args)
{
    const auto destIds = backlogDestinationIds(args);
    if (destIds.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-clear-backlog requires at least one destination id"),
                         QStringLiteral("invalid-request"));
    }
    // History acts on configured rows. Maintenance clients may explicitly clear orphaned obligations.
    if (args.value(QStringLiteral("require_configured")).toBool()) {
        const auto destinations = m_core.scrobbleDestinations();
        for (const auto &id : destIds) {
            if (!destinations.find(id) || m_core.m_removingScrobblers.contains(id)) {
                return makeError(QStringLiteral("Scrobbler destination unavailable"), QStringLiteral("not-found"));
            }
        }
    }
    int cleared = 0;
    if (m_core.m_delivery != nullptr) {
        cleared = m_core.m_delivery->clearPending(destIds);
        if (cleared < 0) {
            return makeError(m_core.m_delivery->lastError().isEmpty()
                ? QStringLiteral("Failed to clear pending scrobbles")
                : m_core.m_delivery->lastError());
        }
    } else if (m_core.m_listenHistory != nullptr) {
        cleared = m_core.m_listenHistory->clearPending(destIds);
        if (cleared < 0) {
            return makeError(m_core.m_listenHistory->lastError().isEmpty()
                ? QStringLiteral("Failed to clear pending scrobbles")
                : m_core.m_listenHistory->lastError());
        }
    } else {
        return makeError(QStringLiteral("Scrobble backlog unavailable"));
    }
    publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("backlog")}, {
        {QStringLiteral("cleared"), cleared},
    });
    return {
        {QStringLiteral("cleared"), cleared},
        {QStringLiteral("destinations"), QJsonArray::fromStringList(destIds)},
    };
}

QJsonObject RuntimeIpcV2::backfillStatusJson() const
{
    const AppCore::BackfillStatus bf = m_core.backfillStatus();
    const int imported = bf.storedTotal > 0 ? bf.storedTotal : bf.inserted;
    double progress = 0.0;
    if (bf.totalListens > 0) {
        const double num = static_cast<double>(imported > 0 ? imported : bf.processed);
        progress = std::clamp(num / static_cast<double>(bf.totalListens), 0.0, 1.0);
    }
    return {
        {QStringLiteral("running"), bf.running || m_core.m_backfillCredentialPending},
        {QStringLiteral("service"), bf.service},
        {QStringLiteral("progress"), progress},
        {QStringLiteral("imported"), imported},
        {QStringLiteral("total"), bf.totalListens},
        {QStringLiteral("message"), bf.lastMessage},
        {QStringLiteral("can_resume_lb"), m_core.canResumeListenBrainzBackfill()},
        // Backwards-compatible fields.
        {QStringLiteral("processed"), bf.processed},
        {QStringLiteral("inserted"), bf.inserted},
        {QStringLiteral("stored_total"), bf.storedTotal},
        {QStringLiteral("reached_ts"), bf.reachedTs},
        {QStringLiteral("total_listens"), bf.totalListens},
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
    const QString hint = m_core.scrobbleSettings().setting(
        QStringLiteral("scrobble.destination.%1.kind").arg(d.id)).trimmed().toLower();
    if (hint == QLatin1String("maloja") || hint == QLatin1String("listenbrainz") || hint == QLatin1String("custom")) {
        return hint;
    }
    if (d.name.contains(QLatin1String("maloja"), Qt::CaseInsensitive)) {
        return QStringLiteral("maloja");
    }
    return QStringLiteral("custom");
}

QString RuntimeIpcV2::scrobbleDestinationUsername(const ScrobbleDestination &d) const
{
    if (m_core.m_scrobbleSessions != nullptr) {
        const QString acct = m_core.m_scrobbleSessions->status(d.id).account.trimmed();
        if (!acct.isEmpty()) return acct;
    }
    if (d.id == ScrobbleDestinationConfig::lastFmId()) {
        return m_core.scrobbleSettings().setting(QStringLiteral("lastfm.username")).trimmed();
    }
    if (d.id == ScrobbleDestinationConfig::listenBrainzId()) {
        return m_core.scrobbleSettings().setting(QStringLiteral("listenbrainz.username")).trimmed();
    }
    return m_core.scrobbleSettings().setting(
        QStringLiteral("scrobble.destination.%1.username").arg(d.id)).trimmed();
}

QJsonObject RuntimeIpcV2::serializeScrobbleDestination(const ScrobbleDestination &d, int queuedCount, int sentCount,
                                                       bool offline) const
{
    ScrobbleSessions::Status sessStatus;
    if (m_core.m_scrobbleSessions != nullptr) {
        sessStatus = m_core.m_scrobbleSessions->status(d.id);
    }
    const bool tokenSet = sessStatus.backend.has_value() || sessStatus.legacyActive || sessStatus.environmentActive;
    const QString kind = scrobbleDestinationKind(d);
    const QString username = scrobbleDestinationUsername(d);
    const QString endpoint = d.type == ScrobbleDestination::Type::LastFm
        ? QStringLiteral("https://ws.audioscrobbler.com/2.0/")
        : d.apiRoot;
    const QString lastError = m_scrobbleLastErrors.value(d.id);
    const QString lastTestStatus = m_scrobbleLastTestStatus.value(d.id);

    QString statusText;
    if (m_core.m_removingScrobblers.contains(d.id)) {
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

    const bool removing = m_core.m_removingScrobblers.contains(d.id);
    const QString health = removing ? QStringLiteral("busy")
        : offline ? QStringLiteral("unanswered")
        : m_scrobbleHealth.value(d.id, !lastError.isEmpty() || (d.enabled && !tokenSet)
            ? QStringLiteral("bad") : !lastTestStatus.isEmpty() ? QStringLiteral("good") : QStringLiteral("unknown"));
    return {
        {QStringLiteral("id"), d.id},
        {QStringLiteral("health"), health},
        {QStringLiteral("can_adopt"), sessStatus.legacyActive && !removing},
        {QStringLiteral("can_resume"), tokenSet && !removing && (!d.enabled || !lastError.isEmpty())},
        {QStringLiteral("kind"), kind},
        {QStringLiteral("type"),
         d.type == ScrobbleDestination::Type::LastFm ? QStringLiteral("lastfm") : QStringLiteral("listenbrainz")},
        {QStringLiteral("name"), d.name},
        {QStringLiteral("enabled"), d.enabled},
        {QStringLiteral("authenticated"), tokenSet},
        {QStringLiteral("token_set"), tokenSet},
        {QStringLiteral("username"), username},
        {QStringLiteral("endpoint"), endpoint},
        {QStringLiteral("api_root"), d.apiRoot},
        {QStringLiteral("reserved"), d.isReserved()},
        {QStringLiteral("status_text"), statusText},
        {QStringLiteral("queued_count"), queuedCount},
        {QStringLiteral("pending"), queuedCount},
        {QStringLiteral("sent"), sentCount},
        {QStringLiteral("last_error"), lastError},
        {QStringLiteral("storage_backend"), storageBackend},
    };
}

QJsonObject RuntimeIpcV2::handleScrobblersStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const bool offline = m_core.scrobbleOffline();
    const ScrobbleDestinationSet destinations = m_core.scrobbleDestinations();
    const QJsonObject backfill = backfillStatusJson();

    struct CountsOut {
        QHash<QString, int> pending;
        QHash<QString, int> sent;
    };

    auto *ctx = new QObject(this);
    ensureLibraryReader()->read(
        ctx, 1,
        [destinations](LibraryReader::Stores &stores) -> CountsOut {
            CountsOut out;
            for (const ScrobbleDestination &d : destinations.items) {
                out.pending.insert(d.id, stores.deliveryCount(d.id, false));
                out.sent.insert(d.id, stores.deliveryCount(d.id, true));
            }
            return out;
        },
        [this, ctx, offline, destinations, backfill, reply = std::move(reply)](Async::Result<CountsOut> res) mutable {
            ctx->deleteLater();
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Scrobblers status failed") : res.error.message));
                return;
            }
            QJsonArray arr;
            for (const ScrobbleDestination &d : destinations.items) {
                arr.append(serializeScrobbleDestination(
                    d, res.value->pending.value(d.id, 0), res.value->sent.value(d.id, 0), offline));
            }
            const ListenTracker::Policy threshold = m_core.scrobbleThreshold();
            reply({
                {QStringLiteral("offline"), offline},
                {QStringLiteral("scrobble_percent"), threshold.percent},
                {QStringLiteral("scrobble_min_secs"), threshold.minSecs},
                {QStringLiteral("destinations"), arr},
                {QStringLiteral("backfill"), backfill},
            });
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleScrobblersSetOffline(const QJsonObject &args)
{
    if (!args.value(QStringLiteral("offline")).isBool()) {
        return makeError(QStringLiteral("scrobblers-set-offline needs boolean \"offline\""),
                         QStringLiteral("invalid-request"));
    }
    m_core.setScrobbleOffline(args.value(QStringLiteral("offline")).toBool());
    publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("offline")}, {
        {QStringLiteral("offline"), m_core.scrobbleOffline()},
    });
    return {{QStringLiteral("offline"), m_core.scrobbleOffline()}};
}

QJsonObject RuntimeIpcV2::handleScrobblersSetThreshold(const QJsonObject &args)
{
    auto parseStrictInt = [&args](QLatin1String key, int minVal, int maxVal, int &out) -> bool {
        const QJsonValue value = args.value(key);
        if (!value.isDouble()) return false;
        const double num = value.toDouble();
        if (!std::isfinite(num) || std::floor(num) != num) return false;
        if (num < static_cast<double>(minVal) || num > static_cast<double>(maxVal)) return false;
        out = static_cast<int>(num);
        return true;
    };

    ListenTracker::Policy policy;
    if (!parseStrictInt(QLatin1String("scrobble_percent"),
                        ListenTracker::Policy::kMinPercent, ListenTracker::Policy::kMaxPercent,
                        policy.percent)
        || !parseStrictInt(QLatin1String("scrobble_min_secs"),
                           ListenTracker::Policy::kMinSeconds, ListenTracker::Policy::kMaxSeconds,
                           policy.minSecs)) {
        return makeError(
            QStringLiteral("scrobblers-set-threshold requires integer \"scrobble_percent\" (1 to 100) and \"scrobble_min_secs\" (1 to 3600)"),
            QStringLiteral("invalid-request"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));

    m_core.persistScrobbleThreshold(
        policy, this,
        [this, policy, sharedReply](bool ok, const QString &error) mutable {
            if (!ok) {
                if (*sharedReply) {
                    (*sharedReply)(makeError(
                        error.isEmpty() ? QStringLiteral("Failed to save scrobble threshold settings.") : error,
                        QStringLiteral("storage-error")));
                }
                return;
            }
            publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("threshold")}, {
                {QStringLiteral("scrobble_percent"), policy.percent},
                {QStringLiteral("scrobble_min_secs"), policy.minSecs},
            });
            if (*sharedReply) {
                (*sharedReply)({
                    {QStringLiteral("scrobble_percent"), policy.percent},
                    {QStringLiteral("scrobble_min_secs"), policy.minSecs},
                });
            }
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleScrobblerSetEnabled(const QJsonObject &args)
{
    const QString id = args.value(QStringLiteral("id")).toString().trimmed();
    if (id.isEmpty() || !args.value(QStringLiteral("enabled")).isBool()) {
        return makeError(QStringLiteral("scrobbler-set-enabled requires \"id\" and boolean \"enabled\""),
                         QStringLiteral("invalid-request"));
    }
    auto destinations = m_core.scrobbleDestinations();
    if (!destinations.find(id)) {
        return makeError(QStringLiteral("Unknown scrobbler destination"), QStringLiteral("not-found"));
    }
    const bool enabled = args.value(QStringLiteral("enabled")).toBool();
    destinations.setEnabled(id, enabled);
    m_core.setScrobbleDestinations(destinations);
    if (enabled) {
        m_scrobbleLastErrors.remove(id);
    }
    publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("destination_enabled")}, {
        {QStringLiteral("id"), id},
        {QStringLiteral("enabled"), enabled},
    });
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("enabled"), enabled},
    };
}

QJsonObject RuntimeIpcV2::handleScrobblerAdd(const QJsonObject &args)
{
    QString rawToken = args.value(QStringLiteral("token")).toString();
    const auto wipeToken = muzaiten::native::makeScopeGuard([&rawToken] { wipeQString(rawToken); });

    const QString kindRaw = args.value(QStringLiteral("kind")).toString().trimmed().toLower();
    const QString kind = kindRaw.isEmpty() ? QStringLiteral("custom") : kindRaw;
    if (kind == QLatin1String("lastfm")) {
        return makeError(QStringLiteral("Last.fm is a built-in destination; configure it directly instead of adding a new one."),
                         QStringLiteral("invalid-request"));
    }
    if (kind != QLatin1String("listenbrainz") && kind != QLatin1String("maloja") && kind != QLatin1String("custom")) {
        return makeError(QStringLiteral("scrobbler-add \"kind\" must be listenbrainz, maloja, or custom"),
                         QStringLiteral("invalid-request"));
    }

    QString endpointRaw = args.value(QStringLiteral("endpoint")).toString().trimmed();
    if (endpointRaw.isEmpty()) endpointRaw = args.value(QStringLiteral("api_root")).toString().trimmed();
    if (endpointRaw.isEmpty()) endpointRaw = args.value(QStringLiteral("url")).toString().trimmed();
    if (endpointRaw.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-add requires a server \"endpoint\""),
                         QStringLiteral("invalid-request"));
    }

    const ListenBrainzUrl::Normalized normalized = ListenBrainzUrl::normalizeBase(endpointRaw);
    if (!normalized.valid) {
        return makeError(normalized.error.isEmpty() ? QStringLiteral("Invalid server endpoint URL") : normalized.error,
                         QStringLiteral("invalid-request"));
    }

    std::optional<ExtensionSecretBackend> explicitBackend;
    if (args.contains(QStringLiteral("backend")) && !args.value(QStringLiteral("backend")).toString().trimmed().isEmpty()) {
        explicitBackend = parseVaultBackend(args.value(QStringLiteral("backend")).toString());
        if (!explicitBackend) {
            return makeError(QStringLiteral("Invalid credential storage backend; expected keyring, passphrase, or memory"),
                             QStringLiteral("invalid-request"));
        }
    }

    const QString nameArg = args.value(QStringLiteral("name")).toString().trimmed();
    const QString username = args.value(QStringLiteral("username")).toString().trimmed();
    const bool enabled = args.value(QStringLiteral("enabled")).toBool(false);

    ScrobbleDestinationSet minted;
    const QString id = minted.addCustom(nameArg.isEmpty() ? normalized.apiRoot : nameArg, normalized.apiRoot, enabled);
    const ScrobbleDestination *created = minted.find(id);
    if (created == nullptr) {
        return makeError(QStringLiteral("Failed to create scrobbler destination"));
    }
    const ScrobbleDestination dest = *created;

    m_core.saveScrobbleDestination(dest, /*newDestination=*/true);
    if (kind != QLatin1String("custom")) {
        m_core.scrobbleSettings().setSetting(QStringLiteral("scrobble.destination.%1.kind").arg(id), kind);
    }
    if (!username.isEmpty()) {
        m_core.scrobbleSettings().setSetting(QStringLiteral("scrobble.destination.%1.username").arg(id), username);
    }

    const QString trimmedToken = rawToken.trimmed();
    QString tokenCopy = trimmedToken;
    const auto wipeCopy = muzaiten::native::makeScopeGuard([&tokenCopy] { wipeQString(tokenCopy); });
    wipeQString(rawToken);

    if (tokenCopy.isEmpty()) {
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("destinations")}, {
            {QStringLiteral("id"), id},
        });
        return {
            {QStringLiteral("id"), id},
            {QStringLiteral("destination"), serializeScrobbleDestination(dest, 0, 0, m_core.scrobbleOffline())},
        };
    }

    auto secretVal = ScrobbleSessions::secret(std::move(tokenCopy));
    wipeQString(tokenCopy);
    if (!secretVal) {
        return makeError(QStringLiteral("Enter a valid single-line token of up to 16 KiB."),
                         QStringLiteral("invalid-request"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    ExtensionSecretBackend chosenBackend = explicitBackend.value_or(
        m_core.m_extensions != nullptr ? m_core.m_extensions->secretStatus().backend : ExtensionSecretBackend::Keyring);
    if (!explicitBackend && chosenBackend == ExtensionSecretBackend::Passphrase
        && !m_core.scrobbleSecrets().vaultState().unlocked) {
        chosenBackend = ExtensionSecretBackend::SessionMemory;
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    QPointer<RuntimeIpcV2> self(this);
    auto finishStore = [self, id, dest, sharedReply](ScrobbleSessions::Result result) mutable {
        if (!self || !*sharedReply) return;
        self->publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("destinations"), QStringLiteral("credentials")}, {
            {QStringLiteral("id"), id},
        });
        if (result != ScrobbleSessions::Result::Ok) {
            (*sharedReply)(makeError(scrobbleStorageOutcomeText(result), QStringLiteral("credential-storage-error")));
            return;
        }
        (*sharedReply)({
            {QStringLiteral("id"), id},
            {QStringLiteral("destination"), self->serializeScrobbleDestination(dest, 0, 0, self->m_core.scrobbleOffline())},
        });
    };

    m_core.storeScrobbleCredential(
        id, chosenBackend, secretVal,
        [self, id, explicitBackend, chosenBackend, secretVal, finishStore = std::move(finishStore)](ScrobbleSessions::Result result) mutable {
            if (!self) return;
            if (result != ScrobbleSessions::Result::Ok && !explicitBackend
                && chosenBackend != ExtensionSecretBackend::SessionMemory) {
                const ExtensionSecretBackend fallback = self->m_core.scrobbleSecrets().vaultState().unlocked
                    ? ExtensionSecretBackend::Passphrase
                    : ExtensionSecretBackend::SessionMemory;
                self->m_core.storeScrobbleCredential(id, fallback, std::move(secretVal), std::move(finishStore));
                return;
            }
            finishStore(result);
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleScrobblerRemove(const QJsonObject &args)
{
    const QString id = args.value(QStringLiteral("id")).toString().trimmed();
    if (id.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-remove requires \"id\""), QStringLiteral("invalid-request"));
    }
    const auto destinations = m_core.scrobbleDestinations();
    const ScrobbleDestination *dest = destinations.find(id);
    if (dest == nullptr) {
        return makeError(QStringLiteral("Unknown scrobbler destination"), QStringLiteral("not-found"));
    }
    if (dest->isReserved() || !ScrobbleDestinationConfig::isCustomId(id)) {
        return makeError(QStringLiteral("Built-in scrobbler destinations cannot be removed."),
                         QStringLiteral("invalid-request"));
    }
    if (m_core.m_removingScrobblers.contains(id)) {
        return makeError(QStringLiteral("This scrobbler destination is already being removed."),
                         QStringLiteral("busy"));
    }

    auto conn = std::make_shared<QMetaObject::Connection>();
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([conn] {
        QObject::disconnect(*conn);
    }) : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));

    *conn = connect(&m_core, &AppCore::scrobbleRemovalChanged, this,
                    [this, id, conn, sharedReply](const QString &changedId, ScrobbleRemovalStatus status) mutable {
                        if (changedId != id || status.stage == ScrobbleRemovalStatus::Stage::Removing) {
                            return;
                        }
                        QObject::disconnect(*conn);
                        if (!*sharedReply) return;
                        if (status.stage == ScrobbleRemovalStatus::Stage::Removed) {
                            m_core.scrobbleSettings().removeSetting(QStringLiteral("scrobble.destination.%1.kind").arg(id));
                            m_core.scrobbleSettings().removeSetting(QStringLiteral("scrobble.destination.%1.username").arg(id));
                            m_scrobbleLastErrors.remove(id);
                            m_scrobbleLastTestStatus.remove(id);
                            publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("destinations")}, {
                                {QStringLiteral("id"), id},
                                {QStringLiteral("removed"), true},
                            });
                            (*sharedReply)({
                                {QStringLiteral("id"), id},
                                {QStringLiteral("removed"), true},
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
    return {};
}

QJsonObject RuntimeIpcV2::handleScrobblerCredentialsSet(const QJsonObject &args)
{
    QString rawToken = args.value(QStringLiteral("token")).toString();
    QString rawApiKey = args.value(QStringLiteral("api_key")).toString();
    QString rawApiSecret = args.contains(QStringLiteral("api_secret"))
        ? args.value(QStringLiteral("api_secret")).toString()
        : args.value(QStringLiteral("shared_secret")).toString();
    const auto wipeAllSecrets = muzaiten::native::makeScopeGuard([&rawToken, &rawApiKey, &rawApiSecret] {
        wipeQString(rawToken);
        wipeQString(rawApiKey);
        wipeQString(rawApiSecret);
    });

    const QString id = args.value(QStringLiteral("id")).toString().trimmed();
    if (id.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-credentials-set requires \"id\""),
                         QStringLiteral("invalid-request"));
    }
    const auto destinations = m_core.scrobbleDestinations();
    const ScrobbleDestination *existing = destinations.find(id);
    if (existing == nullptr) {
        return makeError(QStringLiteral("Unknown scrobbler destination"), QStringLiteral("not-found"));
    }

    const bool hasUsername = args.contains(QStringLiteral("username"));
    const QString username = args.value(QStringLiteral("username")).toString().trimmed();
    const bool hasEndpoint = args.contains(QStringLiteral("endpoint")) || args.contains(QStringLiteral("api_root"));
    const QString endpointRaw = args.contains(QStringLiteral("endpoint"))
        ? args.value(QStringLiteral("endpoint")).toString().trimmed()
        : args.value(QStringLiteral("api_root")).toString().trimmed();
    const bool hasToken = args.contains(QStringLiteral("token"));
    const bool clearToken = args.value(QStringLiteral("clear_token")).toBool(false)
        || args.value(QStringLiteral("disconnect")).toBool(false);
    const bool hasApiKey = args.contains(QStringLiteral("api_key"));
    const bool hasApiSecret = args.contains(QStringLiteral("api_secret")) || args.contains(QStringLiteral("shared_secret"));

    if (id == ScrobbleDestinationConfig::lastFmId()) {
        if (hasApiKey) {
            QString k = rawApiKey.trimmed();
            const auto wipeK = muzaiten::native::makeScopeGuard([&k] { wipeQString(k); });
            if (k.isEmpty()) m_core.scrobbleSettings().removeSetting(QStringLiteral("lastfm.apiKey"));
            else m_core.scrobbleSettings().setSetting(QStringLiteral("lastfm.apiKey"), k);
        }
        if (hasApiSecret) {
            QString s = rawApiSecret.trimmed();
            const auto wipeS = muzaiten::native::makeScopeGuard([&s] { wipeQString(s); });
            if (s.isEmpty()) m_core.scrobbleSettings().removeSetting(QStringLiteral("lastfm.sharedSecret"));
            else m_core.scrobbleSettings().setSetting(QStringLiteral("lastfm.sharedSecret"), s);
        }
        if (hasUsername) {
            if (username.isEmpty()) m_core.scrobbleSettings().removeSetting(QStringLiteral("lastfm.username"));
            else m_core.scrobbleSettings().setSetting(QStringLiteral("lastfm.username"), username);
        }
        if (clearToken) {
            auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
            if (!reply) {
                if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
                return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
            }
            QPointer<RuntimeIpcV2> self(this);
            m_core.disconnectScrobbleCredential(id, [self, id, reply = std::move(reply)](ScrobbleSessions::Result result) mutable {
                if (!self) return;
                if (result != ScrobbleSessions::Result::Ok) {
                    reply(makeError(scrobbleStorageOutcomeText(result)));
                    return;
                }
                self->publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("credentials")}, {{QStringLiteral("id"), id}});
                reply({{QStringLiteral("id"), id}, {QStringLiteral("token_set"), false}});
            });
            return {};
        }
        if (hasToken && !rawToken.trimmed().isEmpty() && !hasApiKey && !hasApiSecret && !hasUsername) {
            return makeError(QStringLiteral("Last.fm sessions are created via browser authentication (scrobbler-lastfm-auth-begin)."),
                             QStringLiteral("invalid-request"));
        }
        m_core.reconfigureScrobblers();
        m_scrobbleLastErrors.remove(id);
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("credentials")}, {{QStringLiteral("id"), id}});
        const auto st = m_core.m_scrobbleSessions->status(id);
        const bool tokenSet = st.backend.has_value() || st.legacyActive || st.environmentActive;
        return {
            {QStringLiteral("id"), id},
            {QStringLiteral("token_set"), tokenSet},
        };
    }

    // ListenBrainz / custom destination.
    ScrobbleDestination updated = *existing;
    bool destModified = false;
    if (hasEndpoint) {
        const ListenBrainzUrl::Normalized normalized = ListenBrainzUrl::normalizeBase(endpointRaw);
        if (!normalized.valid) {
            return makeError(normalized.error.isEmpty() ? QStringLiteral("Invalid endpoint URL") : normalized.error,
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
    if (args.contains(QStringLiteral("name")) && !updated.isReserved()) {
        const QString newName = args.value(QStringLiteral("name")).toString().trimmed();
        if (!newName.isEmpty() && newName != updated.name) {
            updated.name = newName;
            destModified = true;
        }
    }
    if (destModified) {
        m_core.saveScrobbleDestination(updated, /*newDestination=*/false);
    }
    if (hasUsername) {
        const QString userKey = id == ScrobbleDestinationConfig::listenBrainzId()
            ? QStringLiteral("listenbrainz.username")
            : QStringLiteral("scrobble.destination.%1.username").arg(id);
        if (username.isEmpty()) m_core.scrobbleSettings().removeSetting(userKey);
        else m_core.scrobbleSettings().setSetting(userKey, username);
    }

    if (clearToken) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        QPointer<RuntimeIpcV2> self(this);
        m_core.disconnectScrobbleCredential(id, [self, id, reply = std::move(reply)](ScrobbleSessions::Result result) mutable {
            if (!self) return;
            if (result != ScrobbleSessions::Result::Ok) {
                reply(makeError(scrobbleStorageOutcomeText(result)));
                return;
            }
            self->m_scrobbleLastErrors.remove(id);
            self->m_scrobbleLastTestStatus.remove(id);
            self->publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("credentials")}, {{QStringLiteral("id"), id}});
            reply({{QStringLiteral("id"), id}, {QStringLiteral("token_set"), false}});
        });
        return {};
    }

    if (!hasToken) {
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("credentials")}, {{QStringLiteral("id"), id}});
        const auto st = m_core.m_scrobbleSessions->status(id);
        const bool tokenSet = st.backend.has_value() || st.legacyActive || st.environmentActive;
        return {
            {QStringLiteral("id"), id},
            {QStringLiteral("token_set"), tokenSet},
        };
    }

    std::optional<ExtensionSecretBackend> explicitBackend;
    if (args.contains(QStringLiteral("backend")) && !args.value(QStringLiteral("backend")).toString().trimmed().isEmpty()) {
        explicitBackend = parseVaultBackend(args.value(QStringLiteral("backend")).toString());
        if (!explicitBackend) {
            return makeError(QStringLiteral("Invalid credential storage backend; expected keyring, passphrase, or memory"),
                             QStringLiteral("invalid-request"));
        }
    }

    QString trimmedToken = rawToken.trimmed();
    const auto wipeTrimmed = muzaiten::native::makeScopeGuard([&trimmedToken] { wipeQString(trimmedToken); });
    wipeQString(rawToken);
    auto secretVal = ScrobbleSessions::secret(std::move(trimmedToken));
    wipeQString(trimmedToken);
    if (!secretVal) {
        return makeError(QStringLiteral("Enter a valid single-line token of up to 16 KiB."),
                         QStringLiteral("invalid-request"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const auto currentStatus = m_core.m_scrobbleSessions->status(id);
    ExtensionSecretBackend chosenBackend = explicitBackend.value_or(
        currentStatus.backend.value_or(
            m_core.m_extensions != nullptr ? m_core.m_extensions->secretStatus().backend : ExtensionSecretBackend::Keyring));
    if (!explicitBackend && !currentStatus.backend.has_value()
        && chosenBackend == ExtensionSecretBackend::Passphrase
        && !m_core.scrobbleSecrets().vaultState().unlocked) {
        chosenBackend = ExtensionSecretBackend::SessionMemory;
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    QPointer<RuntimeIpcV2> self(this);
    auto finishStore = [self, id, sharedReply](ExtensionSecretBackend usedBackend, ScrobbleSessions::Result result) mutable {
        if (!self || !*sharedReply) return;
        if (result != ScrobbleSessions::Result::Ok) {
            (*sharedReply)(makeError(scrobbleStorageOutcomeText(result), QStringLiteral("credential-storage-error")));
            return;
        }
        self->m_scrobbleLastErrors.remove(id);
        self->m_scrobbleLastTestStatus.remove(id);
        self->publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("credentials")}, {{QStringLiteral("id"), id}});
        (*sharedReply)({
            {QStringLiteral("id"), id},
            {QStringLiteral("token_set"), true},
            {QStringLiteral("storage_backend"), vaultBackendRpcName(usedBackend)},
        });
    };

    m_core.storeScrobbleCredential(
        id, chosenBackend, secretVal,
        [self, id, explicitBackend, chosenBackend, secretVal, finishStore = std::move(finishStore)](ScrobbleSessions::Result result) mutable {
            if (!self) return;
            if (result != ScrobbleSessions::Result::Ok && !explicitBackend
                && chosenBackend != ExtensionSecretBackend::SessionMemory) {
                const ExtensionSecretBackend fallback = self->m_core.scrobbleSecrets().vaultState().unlocked
                    ? ExtensionSecretBackend::Passphrase
                    : ExtensionSecretBackend::SessionMemory;
                self->m_core.storeScrobbleCredential(id, fallback, std::move(secretVal),
                    [fallback, finishStore = std::move(finishStore)](ScrobbleSessions::Result fallbackResult) mutable {
                        finishStore(fallback, fallbackResult);
                    });
                return;
            }
            finishStore(chosenBackend, result);
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleScrobblerTest(const QJsonObject &args)
{
    const QString id = args.value(QStringLiteral("id")).toString().trimmed();
    if (id.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-test requires \"id\""), QStringLiteral("invalid-request"));
    }
    const auto destinations = m_core.scrobbleDestinations();
    const ScrobbleDestination *dest = destinations.find(id);
    if (dest == nullptr) {
        return makeError(QStringLiteral("Unknown scrobbler destination"), QStringLiteral("not-found"));
    }

    if (dest->type == ScrobbleDestination::Type::LastFm) {
        const auto [key, secret] = m_core.resolvedLastFmCredentials();
        if (key.isEmpty() || secret.isEmpty()) {
            const QString msg = QStringLiteral("Last.fm API key and shared secret are not configured.");
            m_scrobbleLastErrors.insert(id, msg);
            return {
                {QStringLiteral("id"), id},
                {QStringLiteral("passed"), false},
                {QStringLiteral("message"), msg},
            };
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        QPointer<RuntimeIpcV2> self(this);
        m_core.scrobbleCredentialStatus(id, [self, id, reply = std::move(reply)](ScrobbleSessions::Status st) mutable {
            if (!self) return;
            const bool ok = st.result == ScrobbleSessions::Result::Ok;
            const QString username = !st.account.trimmed().isEmpty()
                ? st.account.trimmed()
                : self->m_core.scrobbleSettings().setting(QStringLiteral("lastfm.username")).trimmed();
            QString msg;
            if (ok) {
                msg = username.isEmpty()
                    ? QStringLiteral("Last.fm credentials are configured.")
                    : QStringLiteral("Connected as %1").arg(username);
                self->m_scrobbleLastErrors.remove(id);
                self->m_scrobbleLastTestStatus.insert(id, msg);
            } else {
                msg = QStringLiteral("Last.fm is not authenticated. Sign in with Last.fm first.");
                self->m_scrobbleLastErrors.insert(id, msg);
            }
            self->publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("test")}, {{QStringLiteral("id"), id}});
            reply({
                {QStringLiteral("id"), id},
                {QStringLiteral("passed"), ok},
                {QStringLiteral("username"), username},
                {QStringLiteral("message"), msg},
            });
        });
        return {};
    }

    if (dest->apiRoot.isEmpty()) {
        const QString msg = QStringLiteral("Server endpoint URL is required.");
        m_scrobbleLastErrors.insert(id, msg);
        return {
            {QStringLiteral("id"), id},
            {QStringLiteral("passed"), false},
            {QStringLiteral("message"), msg},
        };
    }

    const auto sessStatus = m_core.m_scrobbleSessions->status(id);
    const bool hasCredential = sessStatus.backend.has_value() || sessStatus.legacyActive || sessStatus.environmentActive;
    if (!hasCredential) {
        const QString msg = QStringLiteral("No token configured for this destination.");
        m_scrobbleLastErrors.insert(id, msg);
        return {
            {QStringLiteral("id"), id},
            {QStringLiteral("passed"), false},
            {QStringLiteral("message"), msg},
        };
    }

    if (m_core.scrobbleOffline()) {
        const QString msg = QStringLiteral("Scrobbling is in offline mode. Disable offline mode to test the connection.");
        return {
            {QStringLiteral("id"), id},
            {QStringLiteral("passed"), false},
            {QStringLiteral("message"), msg},
        };
    }

    if (m_core.m_listenBrainzHub == nullptr) {
        return makeError(QStringLiteral("ListenBrainz service is unavailable"), QStringLiteral("unavailable"));
    }

    const quint64 reqId = ++m_nextScrobbleTestId;
    auto conn = std::make_shared<QMetaObject::Connection>();
    auto timer = new QTimer(this);
    timer->setSingleShot(true);
    QPointer<QTimer> timerPtr(timer);
    auto doneFlag = std::make_shared<bool>(false);

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([conn, timerPtr, doneFlag] {
        *doneFlag = true;
        QObject::disconnect(*conn);
        if (timerPtr) {
            timerPtr->stop();
            timerPtr->deleteLater();
        }
    }) : IpcServer::Reply{};
    if (!reply) {
        timer->deleteLater();
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));

    *conn = connect(m_core.m_listenBrainzHub, &ListenBrainzHub::tokenValidated, this,
                    [this, id, reqId, conn, timer, doneFlag, sharedReply](
                        const QString &destId, quint64 ansId, const ScrobbleTestResult &result) mutable {
                        if (*doneFlag || destId != id || ansId != reqId) return;
                        *doneFlag = true;
                        QObject::disconnect(*conn);
                        timer->stop();
                        timer->deleteLater();

                        bool passed = false;
                        QString msg;
                        switch (result.outcome) {
                        case ScrobbleTestResult::Outcome::Accepted:
                            passed = true;
                            msg = result.userName.isEmpty()
                                ? QStringLiteral("Credential accepted.")
                                : QStringLiteral("Connected as %1").arg(result.userName);
                            m_scrobbleLastErrors.remove(id);
                            m_scrobbleLastTestStatus.insert(id, msg);
                            if (!result.userName.trimmed().isEmpty()) {
                                const QString userKey = id == ScrobbleDestinationConfig::listenBrainzId()
                                    ? QStringLiteral("listenbrainz.username")
                                    : QStringLiteral("scrobble.destination.%1.username").arg(id);
                                m_core.scrobbleSettings().setSetting(userKey, result.userName.trimmed());
                            }
                            break;
                        case ScrobbleTestResult::Outcome::Rejected:
                            msg = QStringLiteral("Token rejected by server.");
                            m_scrobbleLastErrors.insert(id, msg);
                            break;
                        case ScrobbleTestResult::Outcome::StorageUnavailable:
                            msg = result.error.isEmpty()
                                ? QStringLiteral("Credential storage is unavailable.")
                                : result.error;
                            m_scrobbleLastErrors.insert(id, msg);
                            break;
                        case ScrobbleTestResult::Outcome::Unanswered:
                            msg = result.error.isEmpty()
                                ? QStringLiteral("No answer from server.")
                                : result.error;
                            m_scrobbleLastErrors.insert(id, msg);
                            break;
                        }
                        m_scrobbleHealth.insert(id, passed ? QStringLiteral("good")
                            : result.outcome == ScrobbleTestResult::Outcome::Unanswered
                            ? QStringLiteral("unanswered") : QStringLiteral("bad"));
                        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("test")}, {{QStringLiteral("id"), id}});
                        if (*sharedReply) {
                            (*sharedReply)({
                                {QStringLiteral("id"), id},
                                {QStringLiteral("passed"), passed},
                                {QStringLiteral("username"), result.userName},
                                {QStringLiteral("message"), msg},
                            });
                        }
                    });

    connect(timer, &QTimer::timeout, this, [this, id, conn, timer, doneFlag, sharedReply]() mutable {
        if (*doneFlag) return;
        *doneFlag = true;
        QObject::disconnect(*conn);
        timer->deleteLater();
        const QString msg = QStringLiteral("Timed out waiting for scrobbler test response.");
        m_scrobbleHealth.insert(id, QStringLiteral("unanswered"));
        m_scrobbleLastErrors.insert(id, msg);
        if (*sharedReply) {
            (*sharedReply)({
                {QStringLiteral("id"), id},
                {QStringLiteral("passed"), false},
                {QStringLiteral("message"), msg},
            });
        }
    });
    timer->start(15'000);

    m_core.testScrobbleCredential(id, reqId, dest->apiRoot);
    return {};
}

QJsonObject RuntimeIpcV2::handleScrobblerLastFmAuthBegin(const QJsonObject &args)
{
    const auto [apiKey, apiSecret] = m_core.resolvedLastFmCredentials();
    if (apiKey.isEmpty() || apiSecret.isEmpty()) {
        const QString msg = QStringLiteral("Last.fm API key and shared secret are not configured.");
        return {
            {QStringLiteral("error"), msg},
            {QStringLiteral("code"), QStringLiteral("not-configured")},
            {QStringLiteral("message"), msg},
        };
    }

    std::optional<ExtensionSecretBackend> explicitBackend;
    if (args.contains(QStringLiteral("backend")) && !args.value(QStringLiteral("backend")).toString().trimmed().isEmpty()) {
        explicitBackend = parseVaultBackend(args.value(QStringLiteral("backend")).toString());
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

    auto urlConn = std::make_shared<QMetaObject::Connection>();
    auto failConn = std::make_shared<QMetaObject::Connection>();
    auto timer = new QTimer(this);
    timer->setSingleShot(true);
    QPointer<QTimer> timerPtr(timer);
    auto doneFlag = std::make_shared<bool>(false);

    QPointer<RuntimeIpcV2> self(this);
    auto cleanup = [self, urlConn, failConn, timerPtr] {
        QObject::disconnect(*urlConn);
        QObject::disconnect(*failConn);
        if (timerPtr) {
            timerPtr->stop();
            timerPtr->deleteLater();
        }
        if (self) {
            self->m_supersedeLastFmAuth = {};
        }
    };

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferAuthUrlReply([doneFlag, cleanup] {
        *doneFlag = true;
        cleanup();
    }) : IpcServer::Reply{};
    if (!reply) {
        timer->deleteLater();
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));

    m_supersedeLastFmAuth = [doneFlag, cleanup, sharedReply]() mutable {
        if (*doneFlag) return;
        *doneFlag = true;
        cleanup();
        if (*sharedReply) {
            const QString msg = QStringLiteral("Superseded by a newer Last.fm authentication request.");
            (*sharedReply)({
                {QStringLiteral("error"), msg},
                {QStringLiteral("code"), QStringLiteral("superseded")},
                {QStringLiteral("message"), msg},
            });
        }
    };

    *urlConn = connect(&m_core, &AppCore::lastFmAuthenticationUrlReady, this,
                       [doneFlag, cleanup, sharedReply](const QString &url) mutable {
                           if (*doneFlag) return;
                           *doneFlag = true;
                           cleanup();
                           if (*sharedReply) {
                               (*sharedReply)({
                                   {QStringLiteral("url"), url},
                                   {QStringLiteral("message"),
                                    QStringLiteral("Open the authorization URL in your browser to complete Last.fm sign-in.")},
                               });
                           }
                       });

    *failConn = connect(&m_core, &AppCore::lastFmAuthenticationFailed, this,
                        [doneFlag, cleanup, sharedReply](const QString &message) mutable {
                            if (*doneFlag) return;
                            *doneFlag = true;
                            cleanup();
                            if (*sharedReply) {
                                const QString msg = message.isEmpty()
                                    ? QStringLiteral("Last.fm authentication failed.")
                                    : message;
                                (*sharedReply)({
                                    {QStringLiteral("error"), msg},
                                    {QStringLiteral("code"), QStringLiteral("auth-failed")},
                                    {QStringLiteral("message"), msg},
                                });
                            }
                        });

    connect(timer, &QTimer::timeout, this, [doneFlag, cleanup, sharedReply]() mutable {
        if (*doneFlag) return;
        *doneFlag = true;
        cleanup();
        if (*sharedReply) {
            const QString msg = QStringLiteral("Timed out waiting for Last.fm authorization URL.");
            (*sharedReply)({
                {QStringLiteral("error"), msg},
                {QStringLiteral("code"), QStringLiteral("timeout")},
                {QStringLiteral("message"), msg},
            });
        }
    });
    timer->start(15'000);

    m_core.startLastFmAuthentication(backend);
    return {};
}

QJsonObject RuntimeIpcV2::handleScrobblerBackfillStart(const QJsonObject &args)
{
    const QString service = args.value(QStringLiteral("service")).toString().trimmed().toLower();
    if (service.isEmpty()) {
        return makeError(QStringLiteral("scrobbler-backfill-start requires \"service\" (listenbrainz or lastfm)"),
                         QStringLiteral("invalid-request"));
    }
    const QString result = m_core.startBackfill(service);
    if (result == QLatin1String("unknown-service")) {
        return makeError(QStringLiteral("Unknown backfill service; expected listenbrainz or lastfm"),
                         QStringLiteral("invalid-request"));
    }
    return {
        {QStringLiteral("service"), service},
        {QStringLiteral("result"), result},
        {QStringLiteral("backfill"), backfillStatusJson()},
    };
}

QJsonObject RuntimeIpcV2::handleScrobblerBackfillCancel()
{
    m_core.cancelBackfill();
    return {
        {QStringLiteral("canceled"), true},
        {QStringLiteral("backfill"), backfillStatusJson()},
    };
}

QJsonObject RuntimeIpcV2::handleScrobblerBackfillReset(const QJsonObject &args)
{
    const QString service = args.value(QStringLiteral("service")).toString().trimmed().toLower();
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
    return {
        {QStringLiteral("service"), service},
        {QStringLiteral("result"), result},
        {QStringLiteral("backfill"), backfillStatusJson()},
    };
}

// ============================================================================
// 8. Rating / Preference / Flags
// ============================================================================


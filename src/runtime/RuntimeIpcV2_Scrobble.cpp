#include "runtime/RuntimeIpcV2Internal.h"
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
#include "scrobble/HistoryWriter.h"

namespace {

using muzaiten::native::Json;
namespace nj = muzaiten::native;

using muzaiten::runtime_ipc_detail::computeCollectionSlice;
using muzaiten::runtime_ipc_detail::kMaxCollectionLimit;
using muzaiten::runtime_ipc_detail::makeError;
using muzaiten::runtime_ipc_detail::parseClampedInt;
using muzaiten::runtime_ipc_detail::parseVaultBackend;
using muzaiten::runtime_ipc_detail::vaultBackendRpcName;
using muzaiten::runtime_ipc_detail::wipeString;

constexpr int kDefaultHistoryLimit = 100;

std::string scrobbleStorageOutcomeText(ScrobbleSessions::Result result)
{
    using R = ScrobbleSessions::Result;
    switch (result) {
    case R::Ok: return "Credential available";
    case R::Missing: return "No credential configured";
    case R::Locked: return "Credential storage is locked";
    case R::Denied: return "Credential storage access was denied";
    case R::Unavailable: return "Credential storage is unavailable";
    case R::Busy: return "Credential storage is busy";
    case R::Cancelled: return "The destination or storage changed";
    case R::ReadOnly: return "Credential storage is read-only";
    case R::Damaged: return "The credential vault is damaged";
    case R::Unsupported: return "The credential vault format is unsupported";
    case R::AuthenticationFailed: return "The vault passphrase was rejected";
    case R::InvalidPassphrase: return "Invalid passphrase";
    case R::WrongProfile: return "The vault belongs to a different profile";
    case R::Conflict: return "The stored values conflict or changed during verification";
    case R::VolatileDestination: return "Choose a persistent keyring collection";
    }
    return "Credential storage is unavailable";
}

std::string scrobbleStorageLabel(const std::optional<ExtensionSecretBackend> &backend)
{
    if (!backend) return "player settings";
    switch (*backend) {
    case ExtensionSecretBackend::Keyring: return "System keyring";
    case ExtensionSecretBackend::Passphrase: return "Passphrase vault";
    case ExtensionSecretBackend::SessionMemory: return "Session memory";
    }
    return "credential storage";
}

std::string scrobbleLeftoverName(const ScrobbleSessions::Status &status)
{
    if (!status.leftover) return {};
    return status.leftoverBackend ? vaultBackendRpcName(*status.leftoverBackend) : std::string("legacy");
}

// The reply after a credential change took effect. A copy that stayed behind
// makes it an error that still names the storage in use.
Json scrobbleCredentialReply(const std::string &id, const ScrobbleSessions::Status &status, Json reply)
{
    reply["id"] = id;
    reply["token_set"] = status.backend.has_value();
    if (status.backend) reply["storage_backend"] = vaultBackendRpcName(*status.backend);
    if (status.leftover) {
        const std::string outcome = status.backend
            ? "The sign-in is in " + scrobbleStorageLabel(status.backend) : std::string("The sign-in is disconnected");
        reply["storage_leftover"] = scrobbleLeftoverName(status);
        reply["error"] = std::format("{}, but an old copy is still in {}. Unlock that storage and try again.",
                                     outcome, scrobbleStorageLabel(status.leftoverBackend));
        reply["code"] = "credential-cleanup-incomplete";
    }
    return reply;
}

// The refusal of a new address that needs the user's consent, or null.
Json unencryptedAddressRefusal(const std::string &apiRoot, const Json &args)
{
    if (!ListenBrainzUrl::isUnencrypted(apiRoot) || nj::getBool(args, "allow_unencrypted", false)) return nullptr;
    Json refusal = makeError(std::format("{} is not encrypted. Other people on the network could read your token and "
                                         "listens. To use it anyway, set allow_unencrypted to true.", apiRoot),
                             "unencrypted-confirmation-required");
    refusal["endpoint"] = apiRoot;
    return refusal;
}

} // namespace

Json RuntimeIpcV2::handleHistoryList(const Json &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    const int offset = parseClampedInt(args, "offset", 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, "limit", kDefaultHistoryLimit, 0, kMaxCollectionLimit);
    const std::string filter = muzaiten::native::trimUnicode(nj::getString(args, "filter"));
    std::vector<std::string> destinationIds;
    for (const auto &value : nj::getArrayOrEmpty(args, "destination_ids")) {
        const std::string id = muzaiten::native::trimUnicode(nj::getStringOr(value));
        if (!id.empty()) destinationIds.push_back(id);
    }
    if (destinationIds.empty()) {
        const std::string id = muzaiten::native::trimUnicode(nj::getString(args, "destination_id"));
        if (!id.empty()) destinationIds.push_back(id);
    }

    struct HistoryResult {
        int totalListens = 0;
        std::vector<ListenHistoryStore::HistoryRow> rows;
    };

    // A destination can scope the displayed delivery state without hiding unowed listens.
    const bool scopeOnly = nj::getBool(args, "delivery_scope_only");
    const std::vector<std::string> deliveryScope = scopeOnly ? destinationIds : std::vector<std::string>{};
    if (scopeOnly) destinationIds.clear();
    const bool hasFilter = !filter.empty() || !destinationIds.empty();

    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    const auto alive = m_alive.token();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [filter, destinationIds, offset, limit, hasFilter](LibraryReader::Stores &stores) -> HistoryResult {
            HistoryResult out;
            if (!filter.empty() && destinationIds.empty()) {
                auto page = stores.filteredHistory(filter, [offset, limit](int total) {
                    return computeCollectionSlice(total, offset, limit);
                });
                if (page) {
                    out.totalListens = page->total;
                    out.rows = std::move(page->rows);
                    return out;
                }
            }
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
            const std::vector<ListenHistoryStore::HistoryRow> all = stores.historyRows(0, 0);
            std::vector<ListenHistoryStore::HistoryRow> filtered;
            std::vector<std::string> destIdsStd;
            destIdsStd.reserve(static_cast<std::size_t>(destinationIds.size()));
            for (const std::string &id : destinationIds) destIdsStd.push_back(id);
            for (const auto &row : all) {
                if (!destIdsStd.empty()
                    && std::none_of(destIdsStd.cbegin(), destIdsStd.cend(),
                                    [&row](const std::string &id) { return row.owedTo(id); })) {
                    continue;
                }
                if (!filter.empty()
                    && !muzaiten::native::containsCaseInsensitive(row.track.title, filter)
                    && !muzaiten::native::containsCaseInsensitive(row.track.artistName, filter)
                    && !muzaiten::native::containsCaseInsensitive(row.track.albumTitle, filter)) {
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
                reply(makeError(res.error.message.empty() ? "History read failed"
                                                          : res.error.message));
                return;
            }
            Json rowsArr = Json::array();
            for (const auto &r : res.value->rows) {
                Json deliveries = Json::array();
                for (const auto &d : r.deliveries) {
                    const std::string qDest = d.destinationId;
                    if (!deliveryScope.empty() && !(std::ranges::find(deliveryScope, qDest) != deliveryScope.end())) continue;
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
        return makeError("Deferred IPC reply is unavailable");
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
                const std::string qId = d.id;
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
                reply(makeError(res.error.message.empty() ? "History stats failed"
                                                          : res.error.message));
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
        return makeError("Select local listens and enabled destinations", "invalid-request");
    };
    if (const Json *generation = nj::findField(args, "store_generation")) {
        if (!generation->is_string() || nj::getStringOr(*generation) != m_core.ipcStoreGeneration())
            return makeError("History generation changed", "wrong-generation");
    }
    const Json *single = nj::findField(args, "destination_id");
    const Json *many = nj::findField(args, "destination_ids");
    if (single && many) return invalid();
    Json targets = Json::array();
    if (many) {
        if (many->is_array()) targets = *many;
    } else if (single) {
        targets.push_back(*single);
    }
    const auto configured = m_core.scrobbleDestinations();
    std::vector<std::string> destIds;
    std::vector<std::string> destIdsStd;
    for (const auto &value : targets) {
        const auto id = nj::getStringOr(value);
        const std::string idStd = id;
        const auto *dest = configured.find(idStd);
        if (id.empty() || !dest || !dest->enabled || m_core.m_removingScrobblers.contains(id)) return invalid();
        if (!(std::ranges::find(destIds, id) != destIds.end())) {
            destIds.push_back(id);
            destIdsStd.push_back(idStd);
        }
    }
    if (destIds.empty()) return invalid();

    const bool selected = bool(m_core.m_selectedHistory);
    if (nj::hasField(args, selected ? "ids" : "listen_ids")) return invalid();
    const Json ids = nj::getArrayOrEmpty(args, selected ? "listen_ids" : "ids");
    if (ids.empty()) return invalid();
    if (ids.size() > 5000 || destIds.size() > static_cast<std::size_t>(50000 / static_cast<int>(ids.size())))
        return makeError("Select fewer listens or destinations", "invalid-request");

    // Keep the read and write in this command's scope for replay and effect tracking.
    std::unordered_map<std::string, int> counts;
    int marked;
    if (selected) {
        if (!m_core.m_delivery || m_core.m_deliveryPath.generation != m_core.ipcStoreGeneration())
            return makeError("Selected delivery store unavailable");
        std::vector<std::string> keys;
        std::unordered_set<std::string> seen;
        for (const auto &value : ids) {
            const std::string id = nj::getStringOr(value);
            if (id.empty() || id != muzaiten::native::trimUnicode(id)) return invalid();
            if (!seen.contains(id)) {
                keys.push_back(id);
                seen.insert(id);
            }
        }
        const auto listens = LibraryReader::selectedListens(*m_core.m_selectedHistory, keys);
        if (!listens) return makeError(listens.error());
        std::vector<ScrobbleDeliveryStore::Listen> listensVec(listens->begin(), listens->end());
        marked = m_core.m_delivery->oweSelected(listensVec, destIdsStd, counts);
    } else {
        if (!m_core.m_listenHistory) return makeError("Listening history unavailable");
        std::vector<std::int64_t> rowIds;
        for (const auto &value : ids) {
            const auto id = nj::getInt64Or(value, -1);
            if (id <= 0) return invalid();
            rowIds.push_back(id);
        }
        std::unordered_map<std::string, std::vector<std::int64_t>> byDest;
        for (const auto &idStd : destIdsStd) byDest.emplace(idStd, rowIds);
        marked = m_core.m_listenHistory->markOwed(byDest, &counts, /*requireAll=*/true);
    }
    if (marked < 0) return makeError("Failed to queue selected listens");
    if (marked > 0) {
        std::vector<std::string> changed;
        for (const auto &id : destIds) {
            const auto it = counts.find(id);
            if (it != counts.end() && it->second > 0) changed.push_back(id);
        }
        if (!m_core.scrobbleOffline()) uploadScrobbleBacklog(changed);
        publishDomainEvent("scrobble", {"backlog"}, Json{
            {"marked", marked},
        });
    }
    return Json{
        {"marked", marked},
        {"destinations", nj::toJsonStringArray(destIds)},
    };
}

Json RuntimeIpcV2::handleHistoryForgetBehavior(const Json &args)
{
    const std::string path = muzaiten::native::trimUnicode(nj::getString(args, "path"));
    if (path.empty()) {
        return makeError("history-forget-behavior requires \"path\"", "invalid-request");
    }
    const bool includeImported = nj::getBool(args, "include_imported", false);
    const int affected = m_core.forgetTrackBehaviorForSong(path, includeImported);
    publishDomainEvent("scrobble", {"history"}, Json{
        {"path", path},
        {"affected", affected},
    });
    return Json{
        {"path", path},
        {"include_imported", includeImported},
        {"affected", affected},
    };
}

Json RuntimeIpcV2::handleScrobblerCredentialAction(const Json &args)
{
    const auto id = nj::getString(args, "id");
    const auto action = nj::getString(args, "action");
    const auto destinations = m_core.scrobbleDestinations();
    if (id.empty() || !destinations.find(id)) {
        return makeError("Scrobbler destination not found", "not-found");
    }
    if (action == "resume") {
        m_core.retryScrobbleCredential(id);
        return Json{{"id", id}, {"retried", true}};
    }
    if (action != "adopt" && action != "move") {
        return makeError("Choose adopt, move or resume", "invalid-request");
    }
    const auto backend = parseVaultBackend(nj::getString(args, "backend"));
    if (!backend || *backend == ExtensionSecretBackend::SessionMemory) {
        return makeError("Choose keyring or passphrase storage", "invalid-request");
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }
    if (action == "move") {
        const auto alive = m_alive.token();
        m_core.moveScrobbleCredential(id, *backend,
            [this, alive, id, to = *backend, sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply))](
                ScrobbleSessions::Result result) {
                if (!alive.alive() || !*sharedReply) return;
                if (result != ScrobbleSessions::Result::Ok) {
                    (*sharedReply)(makeError(std::format("Not moved to {}. {}.", scrobbleStorageLabel(to),
                                                         scrobbleStorageOutcomeText(result)),
                                             "credential-storage-error"));
                    return;
                }
                publishDomainEvent("scrobble", {"credentials"}, Json{{"id", id}});
                (*sharedReply)(scrobbleCredentialReply(id, m_core.m_scrobbleSessions->status(id), Json{{"moved", true}}));
            });
        return Json::object();
    }
    m_core.adoptScrobbleCredential(id, *backend,
        [id, sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply))](ScrobbleSessions::Result result) {
            if (!*sharedReply) return;
            if (result != ScrobbleSessions::Result::Ok) {
                (*sharedReply)(makeError(scrobbleStorageOutcomeText(result), "credential-storage-error"));
                return;
            }
            (*sharedReply)(Json{{"id", id}, {"adopted", true}});
        });
    return Json::object();
}

static std::vector<std::string> backlogDestinationIds(const Json &args)
{
    const Json *ids = nj::findField(args, "destination_ids");
    const Json *id = nj::findField(args, "id");
    if (!ids) {
        const std::string single = id ? nj::getStringOr(*id) : std::string{};
        if (single.empty() || single != muzaiten::native::trimUnicode(single)) return {};
        return {single};
    }
    if (!ids->is_array() || id != nullptr) return {};
    std::vector<std::string> result;
    for (const auto &value : *ids) {
        const std::string key = nj::getStringOr(value);
        if (!value.is_string() || key != muzaiten::native::trimUnicode(key)) return {};
        if (!key.empty() && !(std::ranges::find(result, key) != result.end())) result.push_back(key);
    }
    return result;
}

void RuntimeIpcV2::uploadScrobbleBacklog(const std::vector<std::string> &ids)
{
    const auto destinations = m_core.scrobbleDestinations();
    for (const auto &id : ids) {
        const std::string idStd = id;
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
    if (ids.empty()) {
        return makeError("Select a scrobbler destination", "invalid-request");
    }
    if (m_core.scrobbleOffline()) {
        return makeError("Turn off Offline mode to retry pending scrobbles", "offline");
    }

    // Validate the complete scope before waking any worker. A disabled server keeps its queue.
    const auto destinations = m_core.scrobbleDestinations();
    std::vector<std::string> enabled;
    for (const auto &id : ids) {
        const auto *dest = destinations.find(id);
        if (!dest || m_core.m_removingScrobblers.contains(id)) {
            return makeError("Scrobbler destination unavailable", "not-found");
        }
        if (!dest->enabled) continue;
        const bool lastFm = dest->type == ScrobbleDestination::Type::LastFm;
        if (m_core.m_shutdownStarted || (lastFm ? !m_core.m_lastFmScrobbler : !m_core.m_listenBrainzHub)) {
            return makeError("Scrobbler unavailable", "busy");
        }
        enabled.push_back(id);
    }
    if (enabled.empty()) {
        return makeError("Select an enabled scrobbler to retry", "disabled");
    }
    uploadScrobbleBacklog(enabled);
    publishDomainEvent("scrobble", {"retry"}, Json{
        {"destinations", nj::toJsonStringArray(enabled)},
    });
    return Json{
        {"retried", true},
        {"destinations", nj::toJsonStringArray(ids)},
        {"enabled_destinations", nj::toJsonStringArray(enabled)},
    };
}

Json RuntimeIpcV2::handleScrobblerClearBacklog(const Json &args)
{
    const auto destIds = backlogDestinationIds(args);
    if (destIds.empty()) {
        return makeError("scrobbler-clear-backlog requires at least one destination id",
                         "invalid-request");
    }
    std::vector<std::string> destIdsStd;
    destIdsStd.reserve(static_cast<std::size_t>(destIds.size()));
    for (const auto &id : destIds) destIdsStd.push_back(id);
    // History acts on configured rows. Maintenance clients may explicitly clear orphaned obligations.
    if (nj::getBool(args, "require_configured")) {
        const auto destinations = m_core.scrobbleDestinations();
        for (const auto &id : destIds) {
            if (!destinations.find(id) || m_core.m_removingScrobblers.contains(id)) {
                return makeError("Scrobbler destination unavailable", "not-found");
            }
        }
    }
    int cleared = 0;
    if (m_core.m_delivery != nullptr) {
        cleared = m_core.m_delivery->clearPending(destIdsStd);
        if (cleared < 0) {
            const auto err = m_core.m_delivery->lastError();
            return makeError(err.empty()
                ? "Failed to clear pending scrobbles"
                : err);
        }
        m_core.releaseWaitingListens(destIdsStd);
    } else if (m_core.m_listenHistory != nullptr) {
        const auto clear = [&] {
            cleared = m_core.m_listenHistory->clearPending(destIdsStd);
            return cleared >= 0;
        };
        if (m_core.m_historyWriter) m_core.m_historyWriter->clearOwed(destIdsStd, clear);
        else clear();
        if (cleared < 0) {
            const auto err = m_core.m_listenHistory->lastError();
            return makeError(err.empty()
                ? "Failed to clear pending scrobbles"
                : err);
        }
    } else {
        return makeError("Scrobble backlog unavailable");
    }
    publishDomainEvent("scrobble", {"backlog"}, Json{
        {"cleared", cleared},
    });
    return Json{
        {"cleared", cleared},
        {"destinations", nj::toJsonStringArray(destIds)},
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
        {"service", bf.service},
        {"progress", progress},
        {"imported", imported},
        {"total", bf.totalListens},
        {"message", bf.lastMessage},
        {"can_resume_lb", m_core.canResumeListenBrainzBackfill()},
        // Backwards-compatible fields.
        {"processed", bf.processed},
        {"inserted", bf.inserted},
        {"stored_total", bf.storedTotal},
        {"reached_ts", static_cast<std::int64_t>(bf.reachedTs)},
        {"total_listens", bf.totalListens},
    };
}

std::string RuntimeIpcV2::scrobbleDestinationKind(const ScrobbleDestination &d) const
{
    if (d.id == ScrobbleDestinationConfig::lastFmId() || d.type == ScrobbleDestination::Type::LastFm) {
        return "lastfm";
    }
    if (d.id == ScrobbleDestinationConfig::listenBrainzId()) {
        return "listenbrainz";
    }
    const std::string hint = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(m_core.scrobbleSettings().setting(
        "scrobble.destination." + d.id + ".kind")));
    if (hint == "maloja" || hint == "listenbrainz" || hint == "custom") {
        return hint;
    }
    if (muzaiten::native::containsCaseInsensitive(d.name, "maloja")) {
        return "maloja";
    }
    return "custom";
}

std::string RuntimeIpcV2::scrobbleDestinationUsername(const ScrobbleDestination &d) const
{
    if (m_core.m_scrobbleSessions != nullptr) {
        const std::string acct = muzaiten::native::trimUnicode(m_core.m_scrobbleSessions->status(d.id).account);
        if (!acct.empty()) return acct;
    }
    if (d.id == ScrobbleDestinationConfig::lastFmId()) {
        return muzaiten::native::trimUnicode(m_core.scrobbleSettings().setting("lastfm.username"));
    }
    if (d.id == ScrobbleDestinationConfig::listenBrainzId()) {
        return muzaiten::native::trimUnicode(m_core.scrobbleSettings().setting("listenbrainz.username"));
    }
    return muzaiten::native::trimUnicode(m_core.scrobbleSettings().setting(
        "scrobble.destination." + d.id + ".username"));
}

Json RuntimeIpcV2::serializeScrobbleDestination(const ScrobbleDestination &d, int queuedCount, int sentCount,
                                                bool offline) const
{
    ScrobbleSessions::Status sessStatus;
    if (m_core.m_scrobbleSessions != nullptr) {
        sessStatus = m_core.m_scrobbleSessions->status(d.id);
    }
    const bool tokenSet = sessStatus.backend.has_value() || sessStatus.legacyActive || sessStatus.environmentActive;
    const std::string kind = scrobbleDestinationKind(d);
    const std::string username = scrobbleDestinationUsername(d);
    const std::string qId = d.id;
    const std::string endpoint = d.type == ScrobbleDestination::Type::LastFm
        ? "https://ws.audioscrobbler.com/2.0/"
        : d.apiRoot;
    const auto findStr = [](const std::unordered_map<std::string, std::string> &m, const std::string &k,
                            std::string fallback = {}) -> std::string {
        const auto it = m.find(k);
        return it != m.end() ? it->second : std::move(fallback);
    };
    const bool removing = m_core.m_removingScrobblers.contains(qId);
    const std::string lastError = d.enabled && !removing ? findStr(m_scrobbleLastErrors, qId) : std::string{};
    const std::string lastTestStatus = findStr(m_scrobbleLastTestStatus, qId);

    std::string statusText;
    if (removing) {
        statusText = "Removing...";
    } else if (!d.enabled) {
        statusText = "Disabled";
    } else if (!lastError.empty()) {
        statusText = lastError;
    } else if (!lastTestStatus.empty()) {
        statusText = lastTestStatus;
    } else if (offline) {
        statusText = "Offline (buffering locally)";
    } else if (!tokenSet) {
        statusText = "Not authenticated";
    } else if (!username.empty()) {
        statusText = std::format("Connected as {}", username);
    } else {
        statusText = "Ready";
    }

    std::string storageBackend = "none";
    if (sessStatus.backend.has_value()) {
        storageBackend = vaultBackendRpcName(*sessStatus.backend);
    } else if (sessStatus.legacyActive) {
        storageBackend = "legacy";
    } else if (sessStatus.environmentActive) {
        storageBackend = "environment";
    }

    const std::string health = removing ? "busy"
        : !d.enabled ? "unknown"
        : offline ? "unanswered"
        : findStr(m_scrobbleHealth, qId, !lastError.empty() || !tokenSet
            ? "bad" : !lastTestStatus.empty() ? "good" : "unknown");
    return Json{
        {"id", d.id},
        {"health", health},
        {"can_adopt", sessStatus.legacyActive && !removing},
        {"can_resume", d.enabled && tokenSet && !removing && !lastError.empty()},
        {"kind", kind},
        {"type", d.type == ScrobbleDestination::Type::LastFm ? "lastfm" : "listenbrainz"},
        {"name", d.name},
        {"enabled", d.enabled},
        {"authenticated", tokenSet},
        {"token_set", tokenSet},
        {"username", username},
        {"endpoint", endpoint},
        {"api_root", d.apiRoot},
        {"unencrypted", ListenBrainzUrl::isUnencrypted(d.apiRoot)},
        {"reserved", d.isReserved()},
        {"status_text", statusText},
        {"queued_count", queuedCount},
        {"pending", queuedCount},
        {"sent", sentCount},
        {"last_error", lastError},
        {"storage_backend", storageBackend},
        {"storage_leftover", scrobbleLeftoverName(sessStatus)},
    };
}

Json RuntimeIpcV2::handleScrobblersStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    const bool offline = m_core.scrobbleOffline();
    const ScrobbleDestinationSet destinations = m_core.scrobbleDestinations();
    const Json backfill = backfillStatusJson();

    struct CountsOut {
        std::unordered_map<std::string, int> pending;
        std::unordered_map<std::string, int> sent;
    };

    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    const auto alive = m_alive.token();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [destinations](LibraryReader::Stores &stores) -> CountsOut {
            CountsOut out;
            for (const ScrobbleDestination &d : destinations.items) {
                const std::string qId = d.id;
                out.pending[qId] = stores.deliveryCount(qId, false);
                out.sent[qId] = stores.deliveryCount(qId, true);
            }
            return out;
        },
        [this, alive, ctx, offline, destinations, backfill, reply = std::move(reply)](Async::Result<CountsOut> res) mutable {
            if (!alive.alive()) return;
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.empty() ? "Scrobblers status failed"
                                                          : res.error.message));
                return;
            }
            Json arr = Json::array();
            for (const ScrobbleDestination &d : destinations.items) {
                const std::string qId = d.id;
                const auto findInt = [](const std::unordered_map<std::string, int> &m, const std::string &k) {
                    const auto it = m.find(k);
                    return it != m.end() ? it->second : 0;
                };
                arr.push_back(serializeScrobbleDestination(
                    d, findInt(res.value->pending, qId), findInt(res.value->sent, qId), offline));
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
    const Json *offlineVal = nj::findField(args, "offline");
    if (!offlineVal || !offlineVal->is_boolean()) {
        return makeError("scrobblers-set-offline needs boolean \"offline\"",
                         "invalid-request");
    }
    m_core.setScrobbleOffline(offlineVal->get<bool>());
    publishDomainEvent("scrobble", {"offline"}, Json{
        {"offline", m_core.scrobbleOffline()},
    });
    return Json{{"offline", m_core.scrobbleOffline()}};
}

Json RuntimeIpcV2::handleScrobblersSetThreshold(const Json &args)
{
    auto parseStrictInt = [&args](std::string_view key, int minVal, int maxVal, int &out) -> bool {
        const Json *value = nj::findField(args, key);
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
            "scrobblers-set-threshold requires integer \"scrobble_percent\" (1 to 100) and \"scrobble_min_secs\" (1 to 3600)",
            "invalid-request");
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));

    m_core.persistScrobbleThreshold(
        policy, m_alive.token(),
        [this, policy, sharedReply](bool ok, const std::string &error) mutable {
            if (!ok) {
                if (*sharedReply) {
                    (*sharedReply)(makeError(
                        error.empty() ? "Failed to save scrobble threshold settings." : error,
                        "storage-error"));
                }
                return;
            }
            publishDomainEvent("scrobble", {"threshold"}, Json{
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
    const std::string id = muzaiten::native::trimUnicode(nj::getString(args, "id"));
    const Json *enabledVal = nj::findField(args, "enabled");
    if (id.empty() || !enabledVal || !enabledVal->is_boolean()) {
        return makeError("scrobbler-set-enabled requires \"id\" and boolean \"enabled\"",
                         "invalid-request");
    }
    auto destinations = m_core.scrobbleDestinations();
    const std::string idStd = id;
    if (!destinations.find(idStd)) {
        return makeError("Unknown scrobbler destination", "not-found");
    }
    const bool enabled = enabledVal->get<bool>();
    destinations.setEnabled(idStd, enabled);
    m_core.setScrobbleDestinations(destinations);
    if (enabled) {
        m_scrobbleLastErrors.erase(id);
        m_scrobbleLastTestStatus.erase(id);
        m_scrobbleHealth.erase(id);
    }
    publishDomainEvent("scrobble", {"destination_enabled"}, Json{
        {"id", id},
        {"enabled", enabled},
    });
    return Json{
        {"id", id},
        {"enabled", enabled},
    };
}

Json RuntimeIpcV2::handleScrobblerAdd(const Json &args)
{
    std::string rawToken = nj::getString(args, "token");
    const auto wipeToken = muzaiten::native::makeScopeGuard([&rawToken] { wipeString(rawToken); });

    const std::string kindRaw = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "kind")));
    const std::string kind = kindRaw.empty() ? "custom" : kindRaw;
    if (kind == "lastfm") {
        return makeError("Last.fm is a built-in destination; configure it directly instead of adding a new one.",
                         "invalid-request");
    }
    if (kind != "listenbrainz" && kind != "maloja" && kind != "custom") {
        return makeError("scrobbler-add \"kind\" must be listenbrainz, maloja, or custom",
                         "invalid-request");
    }

    std::string endpointRaw = muzaiten::native::trimUnicode(nj::getString(args, "endpoint"));
    if (endpointRaw.empty()) endpointRaw = muzaiten::native::trimUnicode(nj::getString(args, "api_root"));
    if (endpointRaw.empty()) endpointRaw = muzaiten::native::trimUnicode(nj::getString(args, "url"));
    if (endpointRaw.empty()) {
        return makeError("scrobbler-add requires a server \"endpoint\"",
                         "invalid-request");
    }

    const ListenBrainzUrl::Normalized normalized = ListenBrainzUrl::normalizeBase(endpointRaw);
    if (!normalized.valid) {
        return makeError(normalized.error.empty() ? "Invalid server endpoint URL"
                                                  : normalized.error,
                         "invalid-request");
    }
    if (Json refusal = unencryptedAddressRefusal(normalized.apiRoot, args); !refusal.is_null()) return refusal;

    std::optional<ExtensionSecretBackend> explicitBackend;
    if (nj::hasField(args, "backend") && !muzaiten::native::trimUnicode(nj::getString(args, "backend")).empty()) {
        explicitBackend = parseVaultBackend(nj::getString(args, "backend"));
        if (!explicitBackend) {
            return makeError("Invalid credential storage backend; expected keyring, passphrase, or memory",
                             "invalid-request");
        }
    }

    const std::string nameArg = muzaiten::native::trimUnicode(nj::getString(args, "name"));
    const std::string username = muzaiten::native::trimUnicode(nj::getString(args, "username"));
    const bool enabled = nj::getBool(args, "enabled", false);

    // Check the token before anything is saved, so a refused request leaves no
    // destination behind.
    const std::string trimmedToken = muzaiten::native::trimUnicode(rawToken);
    std::string tokenCopy = trimmedToken;
    const auto wipeCopy = muzaiten::native::makeScopeGuard([&tokenCopy] { wipeString(tokenCopy); });
    wipeString(rawToken);
    const bool hasToken = !tokenCopy.empty();
    std::string tokenStd = tokenCopy;
    const auto wipeTokenStd = muzaiten::native::makeScopeGuard([&tokenStd] { ExtensionSecrets::wipe(tokenStd); });
    wipeString(tokenCopy);
    auto secretVal = ScrobbleSessions::secret(std::move(tokenStd));
    if (hasToken && !secretVal) {
        return makeError("Enter a valid single-line token of up to 16 KiB.",
                         "invalid-request");
    }

    ScrobbleDestinationSet minted;
    const std::string idStd = minted.addCustom(nameArg.empty() ? normalized.apiRoot : nameArg, normalized.apiRoot, enabled);
    const ScrobbleDestination *created = minted.find(idStd);
    if (created == nullptr) {
        return makeError("Failed to create scrobbler destination");
    }
    const std::string id = idStd;
    const ScrobbleDestination dest = *created;

    m_core.saveScrobbleDestination(dest, /*newDestination=*/true);
    if (kind != "custom") {
        m_core.scrobbleSettings().setSetting("scrobble.destination." + idStd + ".kind", kind);
    }
    if (!username.empty()) {
        m_core.scrobbleSettings().setSetting("scrobble.destination." + idStd + ".username", username);
    }

    if (!hasToken) {
        publishDomainEvent("scrobble", {"destinations"}, Json{
            {"id", id},
        });
        return Json{
            {"id", id},
            {"destination", serializeScrobbleDestination(dest, 0, 0, m_core.scrobbleOffline())},
        };
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    ExtensionSecretBackend chosenBackend = explicitBackend.value_or(
        m_core.m_extensions != nullptr ? m_core.m_extensions->secretStatus().backend : ExtensionSecretBackend::Keyring);
    if (!explicitBackend && chosenBackend == ExtensionSecretBackend::Passphrase
        && !m_core.scrobbleSecrets().vaultState().unlocked) {
        chosenBackend = ExtensionSecretBackend::SessionMemory;
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    const auto alive = m_alive.token();
    auto finishStore = [this, alive, id, dest, sharedReply](ExtensionSecretBackend usedBackend,
                                                            ScrobbleSessions::Result result) mutable {
        if (!alive.alive() || !*sharedReply) return;
        publishDomainEvent("scrobble", {"destinations", "credentials"}, Json{
            {"id", id},
        });
        if (result != ScrobbleSessions::Result::Ok) {
            // The destination exists, so a retry must name it instead of adding another.
            Json failed = makeError(std::format("Added without a token. Not saved in {}. {}.",
                                                scrobbleStorageLabel(usedBackend), scrobbleStorageOutcomeText(result)),
                                    "credential-storage-error");
            failed["id"] = id;
            (*sharedReply)(std::move(failed));
            return;
        }
        (*sharedReply)(scrobbleCredentialReply(id, m_core.m_scrobbleSessions->status(id), Json{
            {"destination", serializeScrobbleDestination(dest, 0, 0, m_core.scrobbleOffline())},
        }));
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

Json RuntimeIpcV2::handleScrobblerRemove(const Json &args)
{
    const std::string id = muzaiten::native::trimUnicode(nj::getString(args, "id"));
    if (id.empty()) {
        return makeError("scrobbler-remove requires \"id\"", "invalid-request");
    }
    const auto destinations = m_core.scrobbleDestinations();
    const std::string idStd = id;
    const ScrobbleDestination *dest = destinations.find(idStd);
    if (dest == nullptr) {
        return makeError("Unknown scrobbler destination", "not-found");
    }
    if (dest->isReserved() || !ScrobbleDestinationConfig::isCustomId(idStd)) {
        return makeError("Built-in scrobbler destinations cannot be removed.",
                         "invalid-request");
    }
    if (m_core.m_removingScrobblers.contains(id)) {
        return makeError("This scrobbler destination is already being removed.",
                         "busy");
    }

    auto conn = std::make_shared<muzaiten::native::ScopedConnection>();
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply([conn] {
        conn->disconnect();
    }) : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));

    *conn = m_core.scrobbleRemovalChanged.connectScoped(
        m_alive.token(),
        [this, id, idStd, conn, sharedReply](const std::string &changedId, ScrobbleRemovalStatus status) mutable {
            if (changedId != id || status.stage == ScrobbleRemovalStatus::Stage::Removing) {
                return;
            }
            conn->disconnect();
            if (!*sharedReply) return;
            if (status.stage == ScrobbleRemovalStatus::Stage::Removed) {
                m_core.scrobbleSettings().removeSetting("scrobble.destination." + idStd + ".kind");
                m_core.scrobbleSettings().removeSetting("scrobble.destination." + idStd + ".username");
                m_scrobbleLastErrors.erase(id);
                m_scrobbleLastTestStatus.erase(id);
                publishDomainEvent("scrobble", {"destinations"}, Json{
                    {"id", id},
                    {"removed", true},
                });
                (*sharedReply)(Json{
                    {"id", id},
                    {"removed", true},
                });
                return;
            }
            std::string errMsg = "Failed to remove scrobbler destination.";
            if (status.stage == ScrobbleRemovalStatus::Stage::CredentialFailed) {
                errMsg = scrobbleStorageOutcomeText(status.credential);
            } else if (status.stage == ScrobbleRemovalStatus::Stage::HistoryFailed
                       || status.stage == ScrobbleRemovalStatus::Stage::HistoryQueueFailed) {
                errMsg = "Failed to remove scrobbler delivery history.";
            } else if (status.stage == ScrobbleRemovalStatus::Stage::ConfigurationFailed) {
                errMsg = "Failed to save updated scrobbler configuration.";
            }
            (*sharedReply)(makeError(errMsg));
        });

    m_core.removeScrobbleDestination(id);
    return Json::object();
}

Json RuntimeIpcV2::handleScrobblerCredentialsSet(const Json &args)
{
    std::string rawToken = nj::getString(args, "token");
    std::string rawApiKey = nj::getString(args, "api_key");
    std::string rawApiSecret = nj::hasField(args, "api_secret")
        ? nj::getString(args, "api_secret")
        : nj::getString(args, "shared_secret");
    const auto wipeAllSecrets = muzaiten::native::makeScopeGuard([&rawToken, &rawApiKey, &rawApiSecret] {
        wipeString(rawToken);
        wipeString(rawApiKey);
        wipeString(rawApiSecret);
    });

    const std::string id = muzaiten::native::trimUnicode(nj::getString(args, "id"));
    if (id.empty()) {
        return makeError("scrobbler-credentials-set requires \"id\"",
                         "invalid-request");
    }
    const auto destinations = m_core.scrobbleDestinations();
    const std::string idStd = id;
    const ScrobbleDestination *existing = destinations.find(idStd);
    if (existing == nullptr) {
        return makeError("Unknown scrobbler destination", "not-found");
    }

    const bool hasUsername = nj::hasField(args, "username");
    const std::string username = muzaiten::native::trimUnicode(nj::getString(args, "username"));
    const bool hasEndpoint = nj::hasField(args, "endpoint") || nj::hasField(args, "api_root");
    const std::string endpointRaw = nj::hasField(args, "endpoint")
        ? muzaiten::native::trimUnicode(nj::getString(args, "endpoint"))
        : muzaiten::native::trimUnicode(nj::getString(args, "api_root"));
    const bool hasToken = nj::hasField(args, "token");
    const bool clearToken = nj::getBool(args, "clear_token", false)
        || nj::getBool(args, "disconnect", false);
    const bool hasApiKey = nj::hasField(args, "api_key");
    const bool hasApiSecret = nj::hasField(args, "api_secret") || nj::hasField(args, "shared_secret");

    if (idStd == ScrobbleDestinationConfig::lastFmId()) {
        if (hasToken && !muzaiten::native::trimUnicode(rawToken).empty()) {
            return makeError("Last.fm sessions are created via browser authentication (scrobbler-lastfm-auth-begin).",
                             "invalid-request");
        }
        if (clearToken && (hasApiKey || hasApiSecret || hasUsername)) {
            return makeError("Disconnect Last.fm in a request of its own.", "invalid-request");
        }
        if (hasApiKey) {
            std::string k = muzaiten::native::trimUnicode(rawApiKey);
            const auto wipeK = muzaiten::native::makeScopeGuard([&k] { wipeString(k); });
            if (k.empty()) m_core.scrobbleSettings().removeSetting("lastfm.apiKey");
            else m_core.scrobbleSettings().setSetting("lastfm.apiKey", k);
        }
        if (hasApiSecret) {
            std::string s = muzaiten::native::trimUnicode(rawApiSecret);
            const auto wipeS = muzaiten::native::makeScopeGuard([&s] { wipeString(s); });
            if (s.empty()) m_core.scrobbleSettings().removeSetting("lastfm.sharedSecret");
            else m_core.scrobbleSettings().setSetting("lastfm.sharedSecret", s);
        }
        if (hasUsername) {
            if (username.empty()) m_core.scrobbleSettings().removeSetting("lastfm.username");
            else m_core.scrobbleSettings().setSetting("lastfm.username", username);
        }
        if (clearToken) {
            auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
            if (!reply) {
                if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
                return makeError("Deferred IPC reply is unavailable");
            }
            const auto alive = m_alive.token();
            m_core.disconnectScrobbleCredential(id, [this, alive, id, reply = std::move(reply)](ScrobbleSessions::Result result) mutable {
                if (!alive.alive()) return;
                if (result != ScrobbleSessions::Result::Ok) {
                    reply(makeError(scrobbleStorageOutcomeText(result)));
                    return;
                }
                publishDomainEvent("scrobble", {"credentials"}, Json{{"id", id}});
                reply(scrobbleCredentialReply(id, m_core.m_scrobbleSessions->status(id), Json::object()));
            });
            return Json::object();
        }
        m_core.reconfigureScrobblers();
        m_scrobbleLastErrors.erase(id);
        publishDomainEvent("scrobble", {"credentials"}, Json{{"id", id}});
        const auto st = m_core.m_scrobbleSessions->status(idStd);
        const bool tokenSet = st.backend.has_value() || st.legacyActive || st.environmentActive;
        return Json{
            {"id", id},
            {"token_set", tokenSet},
        };
    }

    // ListenBrainz / custom destination.
    AppCore::ScrobbleDestinationChange change;
    if (hasEndpoint) {
        const ListenBrainzUrl::Normalized normalized = ListenBrainzUrl::normalizeBase(endpointRaw);
        if (!normalized.valid) {
            return makeError(normalized.error.empty() ? "Invalid endpoint URL"
                                                      : normalized.error,
                             "invalid-request");
        }
        if (existing->isReserved() && normalized.apiRoot != ListenBrainzUrl::officialApiRoot()) {
            return makeError("Built-in ListenBrainz endpoint cannot be changed.",
                             "invalid-request");
        }
        if (existing->apiRoot != normalized.apiRoot) {
            if (Json refusal = unencryptedAddressRefusal(normalized.apiRoot, args); !refusal.is_null()) {
                refusal["id"] = id;
                return refusal;
            }
        }
        change.apiRoot = normalized.apiRoot;
    }
    if (nj::hasField(args, "name") && !existing->isReserved()) {
        const std::string newName = muzaiten::native::trimUnicode(nj::getString(args, "name"));
        if (!newName.empty()) change.name = newName;
    }
    if (hasUsername) change.username = username;

    if (clearToken) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError("Deferred IPC reply is unavailable");
        }
        const auto alive = m_alive.token();
        m_core.disconnectScrobbleCredential(id, [this, alive, id, change, reply = std::move(reply)](ScrobbleSessions::Result result) mutable {
            if (!alive.alive()) return;
            if (result != ScrobbleSessions::Result::Ok) {
                reply(makeError(scrobbleStorageOutcomeText(result)));
                return;
            }
            m_core.changeScrobbleDestination(id, change);
            m_scrobbleLastErrors.erase(id);
            m_scrobbleLastTestStatus.erase(id);
            publishDomainEvent("scrobble", {"credentials"}, Json{{"id", id}});
            reply(scrobbleCredentialReply(id, m_core.m_scrobbleSessions->status(id), Json::object()));
        });
        return Json::object();
    }

    if (!hasToken) {
        m_core.changeScrobbleDestination(id, change);
        publishDomainEvent("scrobble", {"credentials"}, Json{{"id", id}});
        const auto st = m_core.m_scrobbleSessions->status(idStd);
        const bool tokenSet = st.backend.has_value() || st.legacyActive || st.environmentActive;
        return Json{
            {"id", id},
            {"token_set", tokenSet},
        };
    }

    std::optional<ExtensionSecretBackend> explicitBackend;
    if (nj::hasField(args, "backend") && !muzaiten::native::trimUnicode(nj::getString(args, "backend")).empty()) {
        explicitBackend = parseVaultBackend(nj::getString(args, "backend"));
        if (!explicitBackend) {
            return makeError("Invalid credential storage backend; expected keyring, passphrase, or memory",
                             "invalid-request");
        }
    }

    std::string trimmedToken = muzaiten::native::trimUnicode(rawToken);
    const auto wipeTrimmed = muzaiten::native::makeScopeGuard([&trimmedToken] { wipeString(trimmedToken); });
    wipeString(rawToken);
    std::string tokenStd = trimmedToken;
    const auto wipeTokenStd = muzaiten::native::makeScopeGuard([&tokenStd] { ExtensionSecrets::wipe(tokenStd); });
    wipeString(trimmedToken);
    auto secretVal = ScrobbleSessions::secret(std::move(tokenStd));
    if (!secretVal) {
        return makeError("Enter a valid single-line token of up to 16 KiB.",
                         "invalid-request");
    }

    const auto currentStatus = m_core.m_scrobbleSessions->status(idStd);
    if (currentStatus.legacyActive) {
        return makeError("Move the existing sign-in to private storage first.", "credential-storage-error");
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    // An existing sign-in changes storage only on an explicit choice.
    const bool mayFallBack = !explicitBackend && !currentStatus.backend.has_value();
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
            (*sharedReply)(makeError(std::format("Not saved in {}. {}.", scrobbleStorageLabel(usedBackend),
                                                 scrobbleStorageOutcomeText(result)),
                                     "credential-storage-error"));
            return;
        }
        m_scrobbleLastErrors.erase(id);
        m_scrobbleLastTestStatus.erase(id);
        publishDomainEvent("scrobble", {"credentials"}, Json{{"id", id}});
        (*sharedReply)(scrobbleCredentialReply(id, m_core.m_scrobbleSessions->status(id), Json::object()));
    };

    m_core.storeScrobbleCredential(
        id, chosenBackend, secretVal,
        [this, alive, id, change, mayFallBack, chosenBackend, secretVal, finishStore = std::move(finishStore)](ScrobbleSessions::Result result) mutable {
            if (!alive.alive()) return;
            if (result != ScrobbleSessions::Result::Ok && mayFallBack
                && chosenBackend != ExtensionSecretBackend::SessionMemory) {
                const ExtensionSecretBackend fallback = m_core.scrobbleSecrets().vaultState().unlocked
                    ? ExtensionSecretBackend::Passphrase
                    : ExtensionSecretBackend::SessionMemory;
                m_core.storeScrobbleCredential(id, fallback, std::move(secretVal),
                    [fallback, finishStore = std::move(finishStore)](ScrobbleSessions::Result fallbackResult) mutable {
                        finishStore(fallback, fallbackResult);
                    }, std::move(change));
                return;
            }
            finishStore(chosenBackend, result);
        }, change);
    return Json::object();
}

Json RuntimeIpcV2::handleScrobblerTest(const Json &args)
{
    const std::string id = muzaiten::native::trimUnicode(nj::getString(args, "id"));
    if (id.empty()) {
        return makeError("scrobbler-test requires \"id\"", "invalid-request");
    }
    const auto destinations = m_core.scrobbleDestinations();
    const std::string idStd = id;
    const ScrobbleDestination *dest = destinations.find(idStd);
    if (dest == nullptr) {
        return makeError("Unknown scrobbler destination", "not-found");
    }

    if (dest->type == ScrobbleDestination::Type::LastFm) {
        const auto [key, secret] = m_core.resolvedLastFmCredentials();
        if (key.empty() || secret.empty()) {
            const std::string msg = "Last.fm API key and shared secret are not configured.";
            m_scrobbleLastErrors.insert_or_assign(id, msg);
            return Json{
                {"id", id},
                {"passed", false},
                {"message", msg},
            };
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError("Deferred IPC reply is unavailable");
        }
        const auto alive = m_alive.token();
        m_core.scrobbleCredentialStatus(id, [this, alive, id, reply = std::move(reply)](ScrobbleSessions::Status st) mutable {
            if (!alive.alive()) return;
            const bool ok = st.result == ScrobbleSessions::Result::Ok;
            const std::string acct = muzaiten::native::trimUnicode(st.account);
            const std::string username = !acct.empty()
                ? acct
                : muzaiten::native::trimUnicode(m_core.scrobbleSettings().setting("lastfm.username"));
            std::string msg;
            if (ok) {
                msg = username.empty()
                    ? "Last.fm credentials are configured."
                    : std::format("Connected as {}", username);
                m_scrobbleLastErrors.erase(id);
                m_scrobbleLastTestStatus.insert_or_assign(id, msg);
            } else {
                msg = "Last.fm is not authenticated. Sign in with Last.fm first.";
                m_scrobbleLastErrors.insert_or_assign(id, msg);
            }
            publishDomainEvent("scrobble", {"test"}, Json{{"id", id}});
            reply(Json{
                {"id", id},
                {"passed", ok},
                {"username", username},
                {"message", msg},
            });
        });
        return Json::object();
    }

    if (dest->apiRoot.empty()) {
        const std::string msg = "Server endpoint URL is required.";
        m_scrobbleLastErrors.insert_or_assign(id, msg);
        return Json{
            {"id", id},
            {"passed", false},
            {"message", msg},
        };
    }

    const auto sessStatus = m_core.m_scrobbleSessions->status(idStd);
    const bool hasCredential = sessStatus.backend.has_value() || sessStatus.legacyActive || sessStatus.environmentActive;
    if (!hasCredential) {
        const std::string msg = "No token configured for this destination.";
        m_scrobbleLastErrors.insert_or_assign(id, msg);
        return Json{
            {"id", id},
            {"passed", false},
            {"message", msg},
        };
    }

    if (m_core.scrobbleOffline()) {
        const std::string msg = "Scrobbling is in offline mode. Disable offline mode to test the connection.";
        return Json{
            {"id", id},
            {"passed", false},
            {"message", msg},
        };
    }

    if (m_core.m_listenBrainzHub == nullptr) {
        return makeError("ListenBrainz service is unavailable", "unavailable");
    }

    const std::uint64_t reqId = ++m_nextScrobbleTestId;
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
        return makeError("Deferred IPC reply is unavailable");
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
            std::string msg;
            const std::string userName = result.userName;
            const std::string resErr = result.error;
            switch (result.outcome) {
            case ScrobbleTestResult::Outcome::Accepted:
                passed = true;
                msg = userName.empty()
                    ? "Credential accepted."
                    : std::format("Connected as {}", userName);
                m_scrobbleLastErrors.erase(id);
                m_scrobbleLastTestStatus.insert_or_assign(id, msg);
                if (!muzaiten::native::trimUnicode(userName).empty()) {
                    const std::string userKey = idStd == ScrobbleDestinationConfig::listenBrainzId()
                        ? std::string("listenbrainz.username")
                        : "scrobble.destination." + idStd + ".username";
                    m_core.scrobbleSettings().setSetting(userKey, muzaiten::native::trimUnicode(userName));
                }
                break;
            case ScrobbleTestResult::Outcome::Rejected:
                msg = "Token rejected by server.";
                m_scrobbleLastErrors.insert_or_assign(id, msg);
                break;
            case ScrobbleTestResult::Outcome::StorageUnavailable:
                msg = resErr.empty()
                    ? "Credential storage is unavailable."
                    : resErr;
                m_scrobbleLastErrors.insert_or_assign(id, msg);
                break;
            case ScrobbleTestResult::Outcome::Unanswered:
                msg = resErr.empty()
                    ? "No answer from server."
                    : resErr;
                m_scrobbleLastErrors.insert_or_assign(id, msg);
                break;
            }
            m_scrobbleHealth[id] = passed ? "good"
                : result.outcome == ScrobbleTestResult::Outcome::Unanswered
                ? "unanswered" : "bad";
            publishDomainEvent("scrobble", {"test"}, Json{{"id", id}});
            if (*sharedReply) {
                (*sharedReply)(Json{
                    {"id", id},
                    {"passed", passed},
                    {"username", result.userName},
                    {"message", msg},
                });
            }
        });

    const auto alive = m_alive.token();
    timer->onTimeout([this, alive, id, conn, timer, doneFlag, sharedReply]() mutable {
        if (!alive.alive() || *doneFlag) return;
        *doneFlag = true;
        conn->disconnect();
        timer->stop();
        const std::string msg = "Timed out waiting for scrobbler test response.";
        m_scrobbleHealth[id] = "unanswered";
        m_scrobbleLastErrors[id] = msg;
        if (*sharedReply) {
            (*sharedReply)(Json{
                {"id", id},
                {"passed", false},
                {"message", msg},
            });
        }
    });
    timer->start(15'000);

    m_core.testScrobbleCredential(id, reqId, dest->apiRoot);
    return Json::object();
}

Json RuntimeIpcV2::handleScrobblerLastFmAuthBegin(const Json &args)
{
    const auto [apiKey, apiSecret] = m_core.resolvedLastFmCredentials();
    if (apiKey.empty() || apiSecret.empty()) {
        const std::string msg = "Last.fm API key and shared secret are not configured.";
        return Json{
            {"error", msg},
            {"code", "not-configured"},
            {"message", msg},
        };
    }

    std::optional<ExtensionSecretBackend> explicitBackend;
    if (nj::hasField(args, "backend") && !muzaiten::native::trimUnicode(nj::getString(args, "backend")).empty()) {
        explicitBackend = parseVaultBackend(nj::getString(args, "backend"));
        if (!explicitBackend) {
            return makeError("Invalid credential storage backend; expected keyring, passphrase, or memory",
                             "invalid-request");
        }
    }
    const auto savedBackend = m_core.m_scrobbleSessions->status(ScrobbleDestinationConfig::lastFmId()).backend;
    ExtensionSecretBackend backend = explicitBackend.value_or(savedBackend.value_or(
        m_core.m_extensions != nullptr ? m_core.m_extensions->secretStatus().backend : ExtensionSecretBackend::Keyring));
    if (!explicitBackend && !savedBackend && backend == ExtensionSecretBackend::Passphrase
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
        return makeError("Deferred IPC reply is unavailable");
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));

    m_supersedeLastFmAuth = [doneFlag, cleanup, sharedReply]() mutable {
        if (*doneFlag) return;
        *doneFlag = true;
        cleanup();
        if (*sharedReply) {
            const std::string msg = "Superseded by a newer Last.fm authentication request.";
            (*sharedReply)(Json{
                {"error", msg},
                {"code", "superseded"},
                {"message", msg},
            });
        }
    };

    *urlConn = m_core.lastFmAuthenticationUrlReady.connectScoped(
        alive,
        [doneFlag, cleanup, sharedReply](const std::string &url) mutable {
            if (*doneFlag) return;
            *doneFlag = true;
            cleanup();
            if (*sharedReply) {
                (*sharedReply)(Json{
                    {"url", url},
                    {"message", "Open the authorization URL in your browser to complete Last.fm sign-in."},
                });
            }
        });

    *failConn = m_core.lastFmAuthenticationFailed.connectScoped(
        alive,
        [doneFlag, cleanup, sharedReply](const std::string &message) mutable {
            if (*doneFlag) return;
            *doneFlag = true;
            cleanup();
            if (*sharedReply) {
                const std::string msg = message.empty()
                    ? "Last.fm authentication failed."
                    : message;
                (*sharedReply)(Json{
                    {"error", msg},
                    {"code", "auth-failed"},
                    {"message", msg},
                });
            }
        });

    timer->onTimeout([alive, doneFlag, cleanup, sharedReply]() mutable {
        if (!alive.alive() || *doneFlag) return;
        *doneFlag = true;
        cleanup();
        if (*sharedReply) {
            const std::string msg = "Timed out waiting for Last.fm authorization URL.";
            (*sharedReply)(Json{
                {"error", msg},
                {"code", "timeout"},
                {"message", msg},
            });
        }
    });
    timer->start(15'000);

    m_core.startLastFmAuthentication(backend);
    return Json::object();
}

Json RuntimeIpcV2::handleScrobblerBackfillStart(const Json &args)
{
    const std::string service = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "service")));
    if (service.empty()) {
        return makeError("scrobbler-backfill-start requires \"service\" (listenbrainz or lastfm)",
                         "invalid-request");
    }
    const std::string result = m_core.startBackfill(service);
    if (result == "unknown-service") {
        return makeError("Unknown backfill service; expected listenbrainz or lastfm",
                         "invalid-request");
    }
    return Json{
        {"service", service},
        {"result", result},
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
    const std::string service = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "service")));
    if (service.empty()) {
        return makeError("scrobbler-backfill-reset requires \"service\" (listenbrainz or lastfm)",
                         "invalid-request");
    }
    const std::string result = m_core.resetBackfill(service);
    if (result == "unknown-service") {
        return makeError("Unknown backfill service; expected listenbrainz or lastfm",
                         "invalid-request");
    }
    if (result == "already-running") {
        return makeError("Cannot reset while a backfill is running; cancel it first.",
                         "busy");
    }
    if (result == "history-unavailable") {
        return makeError("Listen history store is unavailable.", "unavailable");
    }
    return Json{
        {"service", service},
        {"result", result},
        {"backfill", backfillStatusJson()},
    };
}

// ============================================================================
// 8. Rating / Preference / Flags
// ============================================================================


#include "runtime/RuntimeIpcV2Internal.h"
#include <cassert>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <format>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "native/Crypto.h"
#include "native/Utf8.h"
#include "native/Json.h"
#include "runtime/LocalFileError.h"

namespace {

using muzaiten::native::Json;
namespace nj = muzaiten::native;

using muzaiten::runtime_ipc_detail::absoluteFilePath;
using muzaiten::runtime_ipc_detail::completeBaseName;
using muzaiten::runtime_ipc_detail::computeCollectionSlice;
using muzaiten::runtime_ipc_detail::fileName;
using muzaiten::runtime_ipc_detail::formatEpochLocalYmdHm;
using muzaiten::runtime_ipc_detail::joinStrings;
using muzaiten::runtime_ipc_detail::kMaxCollectionLimit;
using muzaiten::runtime_ipc_detail::makeError;
using muzaiten::runtime_ipc_detail::mapValue;
using muzaiten::runtime_ipc_detail::parseClampedInt;
using muzaiten::runtime_ipc_detail::parseDoubleOr;
using muzaiten::runtime_ipc_detail::parseInt64Or;
using muzaiten::runtime_ipc_detail::parseIntOr;
using muzaiten::runtime_ipc_detail::pathExists;
using muzaiten::runtime_ipc_detail::pathFileSize;
using muzaiten::runtime_ipc_detail::pathIsFile;
using muzaiten::runtime_ipc_detail::pathIsReadable;
using muzaiten::runtime_ipc_detail::sha256HexStr;
using muzaiten::runtime_ipc_detail::trackSessionJson;

constexpr int kDefaultSnapshotLimit = 200;

std::vector<std::pair<std::string, std::string>> enumerateAlsaCardsFallback()
{
    std::vector<std::pair<std::string, std::string>> cards;
    const auto textOpt = muzaiten::native::readFileText("/proc/asound/cards");
    if (!textOpt) {
        return cards;
    }
    for (const std::string_view line : muzaiten::native::split(*textOpt, '\n')) {
        std::size_t pos = 0;
        const std::size_t len = line.size();
        const auto isSp = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
        const auto isDig = [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; };
        while (pos < len && isSp(line.at(pos))) ++pos;
        const std::size_t digitStart = pos;
        while (pos < len && isDig(line.at(pos))) ++pos;
        if (pos == digitStart) continue;
        const std::string index(line.substr(digitStart, pos - digitStart));
        const std::size_t ws1 = pos;
        while (pos < len && isSp(line.at(pos))) ++pos;
        if (pos == ws1 || pos >= len || line.at(pos) != '[') continue;
        const std::size_t rbracket = line.find(']', pos + 1);
        if (rbracket == std::string_view::npos) continue;
        pos = rbracket + 1;
        while (pos < len && isSp(line.at(pos))) ++pos;
        if (pos >= len || line.at(pos) != ':') continue;
        ++pos;
        while (pos < len && isSp(line.at(pos))) ++pos;
        const std::size_t tokStart = pos;
        while (pos < len && !isSp(line.at(pos))) ++pos;
        if (pos == tokStart) continue;
        const std::size_t ws2 = pos;
        while (pos < len && isSp(line.at(pos))) ++pos;
        if (pos == ws2 || pos >= len || line.at(pos) != '-') continue;
        ++pos;
        const std::size_t ws3 = pos;
        while (pos < len && isSp(line.at(pos))) ++pos;
        if (pos == ws3 || pos >= len) continue;
        const std::string name = muzaiten::native::trimUnicode(line.substr(pos));
        if (name.empty()) continue;
        cards.push_back({name, std::format("hw:{}", index)});
    }
    return cards;
}

std::string outputRouteName(OutputStatus::Route route)
{
    switch (route) {
    case OutputStatus::Route::System: return "system";
    case OutputStatus::Route::Preferred: return "preferred";
    case OutputStatus::Route::Waiting: return "waiting";
    case OutputStatus::Route::Fallback: return "fallback";
    case OutputStatus::Route::Direct: return "direct";
    case OutputStatus::Route::Unsupported: return "unsupported";
    }
    return "system";
}

std::int64_t parseSnapshotSavedAt(const Json &snap)
{
    std::int64_t savedAt = nj::getInt64(snap, "savedAt", 0);
    if (savedAt <= 0) {
        savedAt = static_cast<std::int64_t>(nj::getDouble(snap, "savedAt", 0.0));
    }
    return savedAt;
}

std::string compositeSnapshotKey(const Json &snap)
{
    return std::format("{}|{}|{}", nj::getString(snap, "id"), std::to_string(parseSnapshotSavedAt(snap)), nj::getString(snap, "name"));
}

std::string synthesizeSnapshotName(const Json &snap, const std::string &kind, std::int64_t savedAt, int ordinal)
{
    const std::string explicitName = muzaiten::native::trimUnicode(nj::getString(snap, "name"));
    if (!explicitName.empty()) return explicitName;

    const std::string ts = savedAt > 0
        ? formatEpochLocalYmdHm(savedAt)
        : std::string{};
    const std::string source = muzaiten::native::trimUnicode(nj::getString(snap, "source"));
    if (kind == "radio" || kind == "radio_backlog" || source == "radio") {
        return ts.empty() ? "Radio session" : std::format("Radio session {}", ts);
    }
    if (kind == "previous") {
        return ts.empty() ? "Previous queue" : std::format("Previous queue ({})", ts);
    }
    return ts.empty()
        ? std::format("Saved queue #{}", std::max(1, ordinal))
        : std::format("Saved queue ({})", ts);
}

Json normalizeSnapshotEntry(const Json &snap, const std::string &kind, int ordinal = 1)
{
    std::string key = nj::getString(snap, "key");
    const std::string id = nj::getString(snap, "id");
    if (key.empty()) key = id;
    const std::int64_t savedAt = parseSnapshotSavedAt(snap);
    const int currentIndex = nj::hasField(snap, "index")
        ? nj::getInt(snap, "index", -1)
        : nj::getInt(snap, "currentIndex", -1);
    const Json *tracks = nj::getArray(snap, "tracks");
    return Json{
        {"key", key},
        {"id", id.empty() ? key : id},
        {"kind", kind},
        {"name", synthesizeSnapshotName(snap, kind, savedAt, ordinal)},
        {"source", nj::getString(snap, "source")},
        {"source_kind", nj::getString(snap, "sourceKind")},
        {"source_name", nj::getString(snap, "sourceName")},
        {"saved_at", static_cast<std::int64_t>(savedAt)},
        {"current_index", currentIndex},
        {"track_count", tracks ? static_cast<std::int64_t>(tracks->size()) : nj::getInt64(snap, "trackCount", 0)},
    };
}


std::string reviewToken(const muzaiten::domain::RatingReviewRow &row)
{
    const auto toB64 = [](const std::string &s) {
        return muzaiten::native::toBase64(s);
    };
    const Json identity = Json::array({
        static_cast<std::int64_t>(row.target.id),
        row.target.file,
        static_cast<int>(row.target.state),
        row.attempt.value_or(std::string{}),
        static_cast<std::int64_t>(row.version.value_or(0)),
        row.recording,
        row.edit,
        toB64(row.observedBasis),
        row.difference ? toB64(row.difference->basis) : std::string{},
    });
    return sha256HexStr(muzaiten::native::dumpJsonSafe(identity));
}

bool canResolveRatingRow(const muzaiten::domain::RatingReviewRow &row, bool apply)
{
    using State = muzaiten::domain::RatingIntentState;
    switch (row.target.state) {
    case State::Published:
    case State::Matching:
    case State::Superseded:
    case State::ExternalConflict:
    case State::Ineligible:
        return false;
    default:
        return apply ? row.target.state != State::Pending && row.version.has_value()
                     : row.target.state != State::Cancelled;
    }
}

Json ratingReviewRowJson(const muzaiten::domain::RatingReviewRow &row)
{
    return Json{
        {"id", static_cast<std::int64_t>(row.target.id)},
        {"token", reviewToken(row)},
        {"path", row.path},
        {"file", row.target.file},
        {"recording", row.recording},
        {"title", row.title},
        {"observation", row.observation},
        {"binding", row.binding},
        {"intended_fields", row.intendedFields},
        {"intended_rating", row.intended ? Json(*row.intended) : Json(nullptr)},
        {"observed_rating", row.observed ? Json(*row.observed) : Json(nullptr)},
        {"observed_missing", row.observedMissing},
        {"can_apply", canResolveRatingRow(row, true)},
        {"can_keep_file", canResolveRatingRow(row, false)},
    };
}


} // namespace

bool RuntimeIpcV2::parseTracksOrPathsArg(const Json &args, std::vector<Track> &out, std::string &errOut) const
{
    if (const Json *tracksVal = nj::findField(args, "tracks"); tracksVal && tracksVal->is_array()) {
        for (const auto &item : *tracksVal) {
            if (!item.is_object()) {
                errOut = "Each track entry must be an object";
                return false;
            }
            Track t;
            t.path = nj::getString(item, "path");
            if (t.path.empty()) {
                errOut = "Track entry requires a non-empty \"path\"";
                return false;
            }
            t.title = nj::getString(item, "title");
            if (t.title.empty()) t.title = completeBaseName(t.path);
            t.artistName = nj::getString(item, "artist");
            t.albumTitle = nj::getString(item, "album");
            t.durationMs = static_cast<std::int64_t>(nj::getDouble(item, "duration_ms", 0.0));
            t.queueOccurrenceId = nj::getString(item, "occurrence_id");
            t.extensionConnectionId = nj::getString(item, "extension_connection_id");
            out.push_back(std::move(t));
        }
        return true;
    }
    if (const Json *pathsVal = nj::findField(args, "paths"); pathsVal && pathsVal->is_array()) {
        const auto sources = m_core.radioSources();
        for (const auto &item : *pathsVal) {
            const std::string p = nj::getStringOr(item);
            if (p.empty()) continue;
            const std::string pStd = p;
            if (isExtensionMedia(pStd)) {
                if (!MediaRef::fromUri(pStd)) {
                    errOut = "A requested queue file is unavailable";
                    return false;
                }
                Track t;
                t.path = pStd;
                out.push_back(std::move(t));
                continue;
            }
            Track t = m_core.ipcPathTrack(sources, p);
            if (t.path.empty() && !m_core.m_selectedHistory && pathExists(p)) {
                t.path = absoluteFilePath(p);
                t.title = completeBaseName(t.path);
            }
            if (!t.path.empty()) out.push_back(std::move(t));
        }
        return true;
    }
    errOut = "Expected \"tracks\" or \"paths\" array";
    return false;
}

Json RuntimeIpcV2::handleQueuePlayNext(const Json &args, const std::string &effectiveActor)
{
    const Json *ephemeralArg = nj::findField(args, "ephemeral");
    if (ephemeralArg && !ephemeralArg->is_boolean()) {
        return makeError("ephemeral must be a boolean", "invalid-request");
    }
    const bool ephemeral = ephemeralArg ? ephemeralArg->get<bool>() : false;
    const auto commitPlayNext = [this, ephemeral, effectiveActor](std::vector<Track> tracks) -> Json {
        m_core.hydrateExtensionTracks(tracks);
        if (m_core.m_selectedHistory && !std::ranges::all_of(tracks, &AppCore::isAdmittedCoreTrack)) {
            return makeError("A requested track cannot be queued", "invalid-request");
        }
        const int beforeSize = static_cast<int>(m_core.m_player->queue().size());
        const int queueIdx = m_core.m_player->queueIndex();
        const int playNextIdx = m_core.m_player->playNextInsertIndex();
        const int insertPos = (queueIdx < 0 || beforeSize == 0)
            ? beforeSize
            : std::clamp(playNextIdx > queueIdx && playNextIdx <= beforeSize ? playNextIdx : queueIdx + 1,
                         0, beforeSize);
        Json addedIds = Json::array();
        if (ephemeral && m_core.m_queueSession) {
            addedIds = nj::toJsonStringArray(m_core.m_queueSession->enqueueEphemeral(tracks, true, effectiveActor));
        } else {
            m_core.m_player->playTracksNext(std::vector<Track>(tracks.begin(), tracks.end()), effectiveActor);
            const auto &q = m_core.m_player->queue();
            const int actuallyAdded = std::max(0, static_cast<int>(q.size()) - beforeSize);
            for (int i = insertPos; i < std::min<int>(insertPos + actuallyAdded, static_cast<int>(q.size())); ++i) {
                addedIds.push_back(q.at(static_cast<std::size_t>(i)).queueOccurrenceId);
            }
        }
        m_core.scheduleExtensionQueueBackfill();
        return Json{
            {"status", m_core.ipcStatus()},
            {"revision", static_cast<std::int64_t>(m_core.m_player->queueRevision())},
            {"added", static_cast<int>(addedIds.size())},
            {"occurrence_ids", std::move(addedIds)},
            {"play_next_insert_index", m_core.m_player->playNextInsertIndex()},
            {"undo_depth", m_core.m_player->undoDepthForActor(effectiveActor)},
        };
    };

    if (!m_core.m_selectedHistory) {
        std::vector<Track> tracks;
        std::string err;
        if (!parseTracksOrPathsArg(args, tracks, err)) return makeError(err);
        if (tracks.empty()) return makeError("No tracks supplied");
        return commitPlayNext(std::move(tracks));
    }

    if (nj::hasField(args, "tracks") && nj::hasField(args, "paths")) {
        return makeError("Supply either tracks or paths");
    }

    struct RawTrackOverrides {
        std::string title;
        std::string artist;
        std::string album;
        std::optional<std::int64_t> durationMs;
        std::string occurrenceId;
        std::string extensionConnectionId;
    };
    const auto applyTrackOverrides = [](Track base, const RawTrackOverrides &ov) {
        if (!ov.title.empty()) base.title = ov.title;
        if (!ov.artist.empty()) base.artistName = ov.artist;
        if (!ov.album.empty()) base.albumTitle = ov.album;
        if (ov.durationMs) base.durationMs = *ov.durationMs;
        if (!ov.occurrenceId.empty()) base.queueOccurrenceId = ov.occurrenceId;
        if (!ov.extensionConnectionId.empty()) base.extensionConnectionId = ov.extensionConnectionId;
        return base;
    };

    const auto sources = m_core.radioSources();
    std::vector<std::optional<Track>> resolved;
    std::unordered_map<std::ptrdiff_t, RawTrackOverrides> overridesBySlot;
    std::vector<std::string> unmanagedPaths;
    std::unordered_map<std::string, std::vector<std::ptrdiff_t>> unmanagedSlots;

    if (const Json *tracksVal = nj::findField(args, "tracks"); tracksVal && tracksVal->is_array()) {
        for (const auto &item : *tracksVal) {
            if (!item.is_object()) return makeError("Each track entry must be an object");
            const std::string path = nj::getString(item, "path");
            if (path.empty()) return makeError("Track entry requires a non-empty \"path\"");
            RawTrackOverrides ov;
            ov.title = nj::getString(item, "title");
            ov.artist = nj::getString(item, "artist");
            ov.album = nj::getString(item, "album");
            if (nj::hasField(item, "duration_ms")) {
                ov.durationMs = static_cast<std::int64_t>(nj::getDouble(item, "duration_ms", 0.0));
            }
            ov.occurrenceId = nj::getString(item, "occurrence_id");
            ov.extensionConnectionId = nj::getString(item, "extension_connection_id");

            const std::string pathStd = path;
            if (isExtensionMedia(pathStd)) {
                if (!MediaRef::fromUri(pathStd)) {
                    return makeError("A requested queue file is unavailable");
                }
                Track t;
                t.path = pathStd;
                t.title = (ov.title.empty() ? completeBaseName(path) : ov.title);
                t.artistName = ov.artist;
                t.albumTitle = ov.album;
                t.durationMs = ov.durationMs.value_or(0);
                t.queueOccurrenceId = ov.occurrenceId;
                t.extensionConnectionId = ov.extensionConnectionId;
                resolved.push_back(std::move(t));
                continue;
            }
            if (path.contains('\0') || TrackJson::publicPath(pathStd) != pathStd
                || !pathIsFile(path) || !pathIsReadable(path)) {
                return makeError("A requested queue file is unavailable");
            }
            Track known = m_core.ipcPathTrack(sources, path);
            if (!known.path.empty()) {
                resolved.push_back(applyTrackOverrides(std::move(known), ov));
            } else {
                const std::ptrdiff_t slot = resolved.size();
                resolved.push_back(std::nullopt);
                overridesBySlot.insert_or_assign(slot, std::move(ov));
                auto &slotIndices = unmanagedSlots[path];
                if (slotIndices.empty()) unmanagedPaths.push_back(path);
                slotIndices.push_back(slot);
            }
        }
    } else if (const Json *pathsVal = nj::findField(args, "paths"); pathsVal && pathsVal->is_array()) {
        for (const auto &item : *pathsVal) {
            const std::string p = nj::getStringOr(item);
            if (p.empty() || p.contains('\0')) {
                return makeError("A requested queue file is unavailable");
            }
            const std::string pStd = p;
            if (isExtensionMedia(pStd)) {
                if (!MediaRef::fromUri(pStd)) {
                    return makeError("A requested queue file is unavailable");
                }
                Track t;
                t.path = pStd;
                resolved.push_back(std::move(t));
                continue;
            }
            if (TrackJson::publicPath(pStd) != pStd || !pathIsFile(p) || !pathIsReadable(p)) {
                return makeError("A requested queue file is unavailable");
            }
            Track known = m_core.ipcPathTrack(sources, p);
            if (!known.path.empty()) {
                resolved.push_back(std::move(known));
            } else {
                const std::ptrdiff_t slot = resolved.size();
                resolved.push_back(std::nullopt);
                auto &slotIndices = unmanagedSlots[p];
                if (slotIndices.empty()) unmanagedPaths.push_back(p);
                slotIndices.push_back(slot);
            }
        }
    } else {
        return makeError("Expected \"tracks\" or \"paths\" array");
    }

    if (resolved.empty()) return makeError("No tracks supplied");

    if (!unmanagedPaths.empty()) {
        if (!m_core.m_ipc) return makeError("Deferred IPC reply is unavailable");
        auto ipcCancel = std::make_shared<std::atomic_bool>(false);
        auto deferred = m_core.m_ipc->deferReply([ipcCancel] {
            ipcCancel->store(true, std::memory_order_release);
        });
        if (!deferred) {
            if (m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError("Deferred IPC reply is unavailable");
        }
        const std::vector<std::string> requestedUnmanaged = unmanagedPaths;
        m_core.admitLocalFiles(m_alive.token(), std::move(unmanagedPaths),
            [this, ipcCancel, deferred = std::move(deferred), commitPlayNext, applyTrackOverrides,
             resolved = std::move(resolved), overridesBySlot = std::move(overridesBySlot),
             requestedUnmanaged, unmanagedSlots = std::move(unmanagedSlots)](AppCore::LocalFileAdmissionResult admitted) mutable {
                if (ipcCancel->load(std::memory_order_acquire)) return;
                if (m_core.m_shutdownStarted) {
                    deferred(makeError("Runtime is shutting down"));
                    return;
                }
                std::string firstError = admitted.error;
                for (std::ptrdiff_t k = 0; k < static_cast<std::ptrdiff_t>(requestedUnmanaged.size()); ++k) {
                    const bool ok = k < static_cast<std::ptrdiff_t>(admitted.items.size()) && admitted.items[k].track.has_value()
                        && !admitted.items[k].track->path.empty();
                    if (!ok) {
                        if (firstError.empty() && k < static_cast<std::ptrdiff_t>(admitted.items.size()) && !admitted.items[k].error.empty()) {
                            firstError = admitted.items[k].error;
                        }
                        deferred(makeError(LocalFileError::formatPlaybackError(resolved.size(), firstError)));
                        return;
                    }
                    const Track &admittedTrack = *admitted.items[k].track;
                    for (const std::ptrdiff_t slot : mapValue(unmanagedSlots, requestedUnmanaged.at(k))) {
                        if (const auto ovIt = overridesBySlot.find(slot); ovIt != overridesBySlot.cend()) {
                            resolved[slot] = applyTrackOverrides(admittedTrack, ovIt->second);
                        } else {
                            resolved[slot] = admittedTrack;
                        }
                    }
                }
                std::vector<Track> merged;
                merged.reserve(resolved.size());
                for (auto &slot : resolved) {
                    if (!slot || slot->path.empty()) {
                        deferred(makeError("A requested queue file is unavailable"));
                        return;
                    }
                    merged.push_back(std::move(*slot));
                }
                deferred(commitPlayNext(std::move(merged)));
            },
            [ipcCancel] { return ipcCancel->load(std::memory_order_acquire); });
        return Json::object();
    }

    std::vector<Track> tracks;
    tracks.reserve(resolved.size());
    for (auto &slot : resolved) {
        if (slot && !slot->path.empty()) tracks.push_back(std::move(*slot));
    }
    return commitPlayNext(std::move(tracks));
}

Json RuntimeIpcV2::handleQueueDeduplicate(const std::string &effectiveActor)
{
    const int removed = m_core.m_player->deduplicateQueue(effectiveActor);
    return Json{
        {"status", m_core.ipcStatus()},
        {"revision", static_cast<std::int64_t>(m_core.m_player->queueRevision())},
        {"removed", removed},
        {"undo_depth", m_core.m_player->undoDepthForActor(effectiveActor)},
    };
}

Json RuntimeIpcV2::handleQueueCollapsePlayNext()
{
    m_core.m_player->collapsePlayNext();
    return Json{
        {"status", m_core.ipcStatus()},
        {"revision", static_cast<std::int64_t>(m_core.m_player->queueRevision())},
        {"play_next_insert_index", m_core.m_player->playNextInsertIndex()},
    };
}

Json RuntimeIpcV2::handleQueueSetAutoplay(const Json &args)
{
    const Json *enabledVal = nj::findField(args, "enabled");
    if (!enabledVal || !enabledVal->is_boolean()) {
        return makeError("queue-set-autoplay needs boolean \"enabled\"",
                         "invalid-request");
    }
    m_core.setQueueAutoplay(enabledVal->get<bool>());
    return Json{
        {"enabled", m_core.queueAutoplay()},
        {"status", m_core.ipcStatus()},
    };
}

Json RuntimeIpcV2::handleQueueSetAutoplaySource(const Json &args)
{
    const Json *sourceVal = nj::findField(args, "source");
    if (!sourceVal || !sourceVal->is_string()) {
        return makeError("queue-set-autoplay-source needs string \"source\"",
                         "invalid-request");
    }
    std::string err;
    if (!m_core.setQueueAutoplaySource(nj::getStringOr(*sourceVal), &err)) {
        return makeError(err.empty() ? "Invalid Autoplay source" : err,
                         "invalid-request");
    }
    return Json{
        {"source", m_core.queueAutoplayPreference()},
        {"queue_autoplay_preference", m_core.queueAutoplayPreference()},
        {"queue_autoplay_source", m_core.queueAutoplaySource()},
        {"queue_autoplay_source_id", m_core.queueAutoplaySourceId()},
        {"queue_autoplay_label", m_core.queueAutoplayLabel()},
        {"queue_autoplay_reason", m_core.queueAutoplayReason()},
        {"queue_autoplay_sources", m_core.queueAutoplaySourcesJson()},
        {"status", m_core.ipcStatus()},
    };
}

Json RuntimeIpcV2::handleQueuePlayConfig(const Json &args)
{
    if (!m_core.m_state) return makeError("Runtime settings are unavailable");
    const Json *itemsVal = nj::findField(args, "items");
    const Json *collectionsVal = nj::findField(args, "collections");
    const auto parseMode = [](const Json &val, std::string &out) -> bool {
        if (!val.is_string()) return false;
        const std::string norm = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getStringOr(val)));
        if (norm != "append" && norm != "replace") return false;
        out = norm;
        return true;
    };
    std::string newItems;
    std::string newCollections;
    if (itemsVal && !parseMode(*itemsVal, newItems)) {
        return makeError("items must be \"append\" or \"replace\"",
                         "invalid-request");
    }
    if (collectionsVal && !parseMode(*collectionsVal, newCollections)) {
        return makeError("collections must be \"append\" or \"replace\"",
                         "invalid-request");
    }
    if (itemsVal) {
        m_core.m_state->setSetting("queue.play.items", newItems);
    }
    if (collectionsVal) {
        m_core.m_state->setSetting("queue.play.collections", newCollections);
    }
    const Json cfg = m_core.queuePlayConfigJson();
    if (itemsVal || collectionsVal) {
        publishDomainEvent("queue", {"queue_play_config"},
                           Json{{"queue_play_config", cfg}});
    }
    return Json{
        {"queue_play_config", cfg},
        {"items", nj::getValue(cfg, "items")},
        {"collections", nj::getValue(cfg, "collections")},
    };
}

Json RuntimeIpcV2::handleQueueSetLiveMirror(const Json &args)
{
    if (m_core.m_queueSession == nullptr) {
        return makeError("Queue session is unavailable");
    }
    const Json *enabledVal = nj::findField(args, "enabled");
    if (!enabledVal || !enabledVal->is_boolean()) {
        return makeError("queue-set-live-mirror needs boolean \"enabled\"",
                         "invalid-request");
    }
    const bool enabled = enabledVal->get<bool>();
    m_core.m_queueSession->setPlaylistSyncMode(enabled ? PlaylistSyncMode::LiveMirror : PlaylistSyncMode::Staged);
    return Json{
        {"enabled", m_core.m_queueSession->playlistSyncMode() == PlaylistSyncMode::LiveMirror},
        {"status", m_core.ipcStatus()},
    };
}

Json RuntimeIpcV2::handleQueueLoadMore(const Json &args)
{
    const Json *pagingVal = nj::findField(args, "paging");
    if (pagingVal && !pagingVal->is_boolean())
        return makeError("paging must be a boolean", "invalid-request");
    if (!(pagingVal && pagingVal->get<bool>()) || m_core.queueContinuationKind() == "finite") {
        m_core.requestMoreDynamicQueueTracks();
    }
    return Json{
        {"queue_continuation_kind", m_core.queueContinuationKind()},
        {"queue_can_generate", m_core.queueCanGenerate()},
        {"queue_autoplay_source", m_core.queueAutoplaySource()},
        {"queue_autoplay_source_id", m_core.queueAutoplaySourceId()},
        {"queue_autoplay_preference", m_core.queueAutoplayPreference()},
        {"queue_autoplay_label", m_core.queueAutoplayLabel()},
        {"queue_autoplay_reason", m_core.queueAutoplayReason()},
        {"queue_autoplay_sources", m_core.queueAutoplaySourcesJson()},
        {"queue_autoplay_run", m_core.queueAutoplayRun()},
        {"queue_generated_start_index", m_core.queueGeneratedStartIndex()},
        {"has_more", m_core.dynamicQueueHasMore()},
        {"loading", m_core.dynamicQueueLoading()},
        {"generated", m_core.dynamicQueueIsGenerated()},
        {"status", m_core.ipcStatus()},
    };
}


Json RuntimeIpcV2::stopAfterStatusJson() const
{
    if (m_core.m_player == nullptr) {
        return Json{
            {"active", false},
            {"mode", "off"},
            {"kind", "none"},
            {"remaining", 0},
            {"remaining_tracks", 0},
            {"remaining_ms", 0},
            {"status", m_core.ipcStatus()},
        };
    }
    const auto sa = m_core.m_player->stopAfterStatus();
    std::string kind = "none";
    std::string mode = "off";
    int remaining = 0;
    if (sa.mode == PlayerCore::StopAfterMode::Deadline) {
        kind = "minutes";
        mode = "minutes";
        remaining = static_cast<int>((std::max<std::int64_t>(0, sa.remainingMs) + 59999) / 60000);
    } else if (sa.mode == PlayerCore::StopAfterMode::NaturalCompletions) {
        kind = "completions";
        remaining = sa.remainingCompletions;
        if (m_stopAfterModeLabel == "current"
            || m_stopAfterModeLabel == "count"
            || m_stopAfterModeLabel == "album"
            || m_stopAfterModeLabel == "end") {
            mode = m_stopAfterModeLabel;
        } else {
            mode = sa.remainingCompletions == 1 ? "current" : "count";
        }
    }
    return Json{
        {"active", sa.mode != PlayerCore::StopAfterMode::None},
        {"mode", mode},
        {"kind", kind},
        {"remaining", remaining},
        {"remaining_tracks", sa.remainingCompletions},
        {"remaining_ms", static_cast<std::int64_t>(sa.remainingMs)},
        {"status", m_core.ipcStatus()},
    };
}

Json RuntimeIpcV2::handlePlaybackSpectrum(const Json &args)
{
    const auto unavailable = [] { return Json{{"available", false}}; };
    const auto *player = m_core.m_player;
    const auto occurrence = nj::getString(args, "occurrence_id");
    const auto instance = nj::getString(args, "play_instance_id");
    if (!player || !player->backend() || occurrence.empty() || instance.empty()
        || occurrence != player->currentOccurrenceId() || occurrence != player->playInstanceOccurrenceId()
        || instance != player->playInstanceId() || player->timebaseSnapshot().rate <= 0
        || player->backend()->state() != PlaybackBackend::State::Playing) {
        return unavailable();
    }

    const auto frame = player->backend()->audioAnalysis();
    if (!frame.available || !frame.sequence) return unavailable();

    // Four decimal places bound the JSON payload without losing visible movement.
    Json bands = Json::array();
    for (float band : frame.bands) bands.push_back(std::round(band * 10000.0) / 10000.0);
    return Json{
        {"available", true},
        {"occurrence_id", occurrence},
        {"play_instance_id", instance},
        {"sequence", static_cast<std::int64_t>(frame.sequence)},
        {"bands", std::move(bands)},
        {"level", frame.level},
        {"peak", frame.peak},
    };
}

Json RuntimeIpcV2::handleStopAfterStatus()
{
    return stopAfterStatusJson();
}

Json RuntimeIpcV2::handleStopAfterSet(const Json &args)
{
    if (m_core.m_player == nullptr) {
        return makeError("Player is unavailable", "unavailable");
    }
    const bool hasMode = nj::hasField(args, "mode") && !muzaiten::native::trimUnicode(nj::getString(args, "mode")).empty();
    const std::string mode = hasMode
        ? muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "mode")))
        : muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "kind")));

    if (mode.empty() || mode == "off" || mode == "none") {
        m_core.m_player->cancelStopAfter();
        m_stopAfterModeLabel = "off";
    } else if (mode == "current") {
        m_core.m_player->armStopAfterCompletions(1);
        m_stopAfterModeLabel = "current";
    } else if (mode == "count" || mode == "completions") {
        const int value = nj::hasField(args, "count")
            ? nj::getInt(args, "count", 0)
            : nj::getInt(args, "value", 0);
        if (value <= 0) {
            return makeError("stop-after-set requires a positive \"count\" or \"value\"",
                             "invalid-request");
        }
        m_core.m_player->armStopAfterCompletions(value);
        m_stopAfterModeLabel = "count";
    } else if (mode == "album") {
        const auto &queue = m_core.m_player->queue();
        const int idx = m_core.m_player->queueIndex();
        int remainingInAlbum = 1;
        if (idx >= 0 && static_cast<std::size_t>(idx) < queue.size()) {
            const Track &cur = queue.at(static_cast<std::size_t>(idx));
            remainingInAlbum = 1;
            for (int i = idx + 1; static_cast<std::size_t>(i) < queue.size(); ++i) {
                const Track &next = queue.at(static_cast<std::size_t>(i));
                if (next.albumTitle == cur.albumTitle && next.albumArtistName == cur.albumArtistName) {
                    ++remainingInAlbum;
                } else {
                    break;
                }
            }
        }
        m_core.m_player->armStopAfterCompletions(remainingInAlbum);
        m_stopAfterModeLabel = "album";
    } else if (mode == "end") {
        const auto &queue = m_core.m_player->queue();
        const int idx = m_core.m_player->queueIndex();
        int remainingToEnd = 1;
        if (!queue.empty()) {
            remainingToEnd = idx >= 0 && static_cast<std::size_t>(idx) < queue.size()
                ? static_cast<int>(queue.size()) - idx
                : static_cast<int>(queue.size());
        }
        m_core.m_player->armStopAfterCompletions(std::max(1, remainingToEnd));
        m_stopAfterModeLabel = "end";
    } else if (mode == "minutes") {
        const int value = nj::hasField(args, "minutes")
            ? nj::getInt(args, "minutes", 0)
            : (nj::hasField(args, "value")
                   ? nj::getInt(args, "value", 0)
                   : nj::getInt(args, "count", 0));
        if (value <= 0) {
            return makeError("stop-after-set minutes needs a positive \"value\" or \"minutes\"",
                             "invalid-request");
        }
        m_core.m_player->armStopAfterMinutes(value);
        m_stopAfterModeLabel = "minutes";
    } else {
        return makeError("stop-after-set \"mode\" must be off, current, count, album, end, or minutes",
                         "invalid-request");
    }
    return stopAfterStatusJson();
}

Json RuntimeIpcV2::audioProfileJson(const std::vector<AudioDeviceControl::DeviceState> &directDevices) const
{
    const PlaybackProfile profile = m_core.m_output != nullptr
        ? m_core.m_output->profile()
        : m_core.activePlaybackProfile();
    const bool exclusive = profile.mode == "bit-perfect";

    const std::string sharedSink = exclusive
        ? (profile.sharedSink.empty() ? std::string("auto") : profile.sharedSink)
        : (profile.sink.empty() ? std::string("auto") : profile.sink);
    const std::vector<OutputEndpoint> endpoints = m_core.m_playback != nullptr
        ? m_core.m_playback->sharedEndpoints(sharedSink)
        : std::vector<OutputEndpoint>{};

    Json devicesArr = Json::array();
    std::unordered_set<std::string> seenIds;

    const bool defaultActive = !exclusive && profile.sharedEndpoint.empty();
    devicesArr.push_back(Json{
        {"id", "default"},
        {"name", "System default"},
        {"active", defaultActive},
        {"description", "Follow desktop audio session manager"},
        {"kind", "shared"},
    });
    seenIds.insert("default");

    for (const OutputEndpoint &ep : endpoints) {
        const std::string epName = ep.name;
        if (epName.empty() || seenIds.contains(epName)) continue;
        seenIds.insert(epName);
        devicesArr.push_back(Json{
            {"id", ep.name},
            {"name", ep.label.empty() ? ep.name : ep.label},
            {"active", !exclusive && profile.sharedEndpoint == ep.name},
            {"description", ep.name},
            {"kind", "shared"},
        });
    }

    if (!directDevices.empty()) {
        for (const AudioDeviceControl::DeviceState &dev : directDevices) {
            const std::string id = !dev.stableId.empty() ? dev.stableId : dev.hwPath;
            if (id.empty() || seenIds.contains(id)) continue;
            seenIds.insert(id);
            const bool isActive = exclusive
                && ((!profile.deviceId.empty() && profile.deviceId == dev.stableId)
                    || (!profile.device.empty() && profile.device == dev.hwPath));
            const std::string label = !dev.description.empty() ? dev.description : dev.hwPath;
            std::string desc = dev.hwPath;
            if (dev.heldByPipeWire()) {
                desc += " (held by PipeWire)";
            }
            devicesArr.push_back(Json{
                {"id", id},
                {"hw_path", dev.hwPath},
                {"name", label},
                {"active", isActive},
                {"description", desc},
                {"kind", "direct"},
                {"held_by_pipewire", dev.heldByPipeWire()},
            });
        }
    } else {
        for (const auto &[name, hw] : enumerateAlsaCardsFallback()) {
            if (hw.empty() || seenIds.contains(hw)) continue;
            seenIds.insert(hw);
            const bool isActive = exclusive && profile.device == hw;
            devicesArr.push_back(Json{
                {"id", hw},
                {"hw_path", hw},
                {"name", name.empty() ? hw : name},
                {"active", isActive},
                {"description", std::format("ALSA direct ({})", hw)},
                {"kind", "direct"},
            });
        }
    }

    std::string activeDevice = "default";
    if (exclusive) {
        if (!profile.deviceId.empty()) activeDevice = profile.deviceId;
        else if (!profile.device.empty()) activeDevice = profile.device;
    } else if (!profile.sharedEndpoint.empty()) {
        activeDevice = profile.sharedEndpoint;
    }

    const int resampleRate = m_core.m_database != nullptr
        ? std::max(0, parseIntOr(m_core.m_database->setting("playback.resampleRate", "0"), 0))
        : 0;
    const int bufferMs = m_core.m_database != nullptr
        ? std::max(10, parseIntOr(m_core.m_database->setting("playback.bufferMs", "200"), 200))
        : 200;
    std::string replayGainMode = m_core.m_database != nullptr
        ? muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(m_core.m_database->setting("playback.replayGainMode")))
        : std::string{};
    if (replayGainMode.empty()) {
        replayGainMode = profile.replayGain ? "track" : "off";
    }
    const double replayGainPreampDb = m_core.m_database != nullptr
        ? parseDoubleOr(m_core.m_database->setting("playback.replayGainPreampDb", "0.0"), 0.0)
        : 0.0;
    const int crossfadeMs = m_core.m_database != nullptr
        ? std::max(0, parseIntOr(m_core.m_database->setting("playback.crossfadeMs", "0"), 0))
        : 0;
    const bool gapless = m_core.m_database == nullptr
        || m_core.m_database->setting("playback.gapless", "1") != "0";
    std::string dsdMode = m_core.m_database != nullptr
        ? muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(m_core.m_database->setting("playback.dsdMode", "pcm")))
        : "pcm";
    if (dsdMode.empty()) dsdMode = "pcm";

    const OutputStatus outStatus = m_core.m_playback != nullptr ? m_core.m_playback->outputStatus() : OutputStatus{};
    const auto dsdCap = m_core.m_playback != nullptr ? m_core.m_playback->dsdSupport() : PlaybackBackend::DsdSupport{};
    const bool endpointsSupported = m_core.m_playback != nullptr && m_core.m_playback->supportsSharedEndpoint();
    const bool canReleaseDevice = m_core.m_output != nullptr && m_core.m_output->canReleaseOutputDevice();

    const auto namedEndpoint = [](const std::string &label, const std::string &name) {
        return label.empty() ? name : label;
    };
    std::vector<std::string> statusLines;
    if (outStatus.route == OutputStatus::Route::Direct) {
        statusLines.emplace_back("Playing directly to an ALSA device.");
    } else {
        std::string tr = std::format("Using {}", outStatus.transport.empty()
                                                        ? "no transport"
                                                        : outStatus.transport);
        if (!outStatus.transportNote.empty()) {
            tr += std::format(" ({})", outStatus.transportNote);
        }
        statusLines.push_back(tr + '.');
        const std::string preferred = namedEndpoint(outStatus.preferredLabel, outStatus.preferredEndpoint);
        switch (outStatus.route) {
        case OutputStatus::Route::Waiting:
            statusLines.push_back(std::format("Waiting for {} to return.", preferred));
            break;
        case OutputStatus::Route::Fallback:
            statusLines.push_back(std::format("{} is missing; playing through the system output.", preferred));
            break;
        case OutputStatus::Route::Unsupported:
            statusLines.emplace_back("This transport cannot choose an output; the system decides.");
            break;
        default:
            break;
        }
        if (!outStatus.currentEndpoint.empty()) {
            statusLines.push_back(std::format("Now playing to {}.", namedEndpoint(outStatus.currentLabel, outStatus.currentEndpoint)));
        }
    }

    return Json{
        {"backend", profile.backend},
        {"mode", profile.mode},
        {"sink", profile.sink},
        {"shared_sink", sharedSink},
        {"shared_endpoint", profile.sharedEndpoint},
        {"shared_endpoint_label", profile.sharedEndpointLabel},
        {"shared_software_volume", profile.sharedSoftwareVolume},
        {"shared_allow_resample", profile.sharedAllowResample},
        {"shared_release_sink_on_pause", profile.sharedReleaseSinkOnPause},
        {"device", profile.device},
        {"device_id", profile.deviceId},
        {"device_label", profile.deviceLabel},
        {"devices", std::move(devicesArr)},
        {"active_device", activeDevice},
        {"exclusive", exclusive},
        {"resample_rate", resampleRate},
        {"buffer_ms", bufferMs},
        {"replaygain_mode", replayGainMode},
        {"replaygain_preamp_db", replayGainPreampDb},
        {"crossfade_ms", crossfadeMs},
        {"gapless", gapless},
        {"dsd_mode", dsdMode},
        {"software_volume", profile.softwareVolume},
        {"allow_resample", profile.allowResample},
        {"release_sink_on_pause", profile.releaseSinkOnPause},
        {"read_ahead_mb", profile.readAheadMb},
        {"stream_buffer_mb", profile.streamBufferMb},
        {"auto_release_exclusive", profile.autoReleaseExclusiveDevice},
        {"auto_release_timeout_sec", profile.autoReleaseTimeoutSec},
        {"shared_endpoint_fallback", profile.sharedEndpointFallback},
        {"endpoints_supported", endpointsSupported},
        {"tooling_available", AudioDeviceControl::toolingAvailable()},
        {"can_release_output_device", canReleaseDevice},
        {"route", outputRouteName(outStatus.route)},
        {"output_transport", outStatus.transport},
        {"output_transport_note", outStatus.transportNote},
        {"output_preferred_endpoint", outStatus.preferredEndpoint},
        {"output_preferred_label", outStatus.preferredLabel},
        {"output_current_endpoint", outStatus.currentEndpoint},
        {"output_current_label", outStatus.currentLabel},
        {"output_status_text", joinStrings(statusLines, " ")},
        {"dsd_native_supported", dsdCap.nativePassthrough},
        {"dsd_pcm_supported", dsdCap.pcmDecode},
    };
}

Json RuntimeIpcV2::handleAudioProfileStatus()
{
    if (!AudioDeviceControl::toolingAvailable()) {
        return audioProfileJson({});
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return audioProfileJson({});
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    AudioDeviceControl::readSnapshot(ctx->token(), [this, ctx, sharedReply](const AudioDeviceControl::Snapshot &snap) mutable {
        if (*sharedReply) {
            const auto devs = AudioDeviceControl::enumerate(snap);
            (*sharedReply)(audioProfileJson(std::vector<AudioDeviceControl::DeviceState>(devs.begin(), devs.end())));
        }
    });
    return Json::object();
}

Json RuntimeIpcV2::handleAudioProfileSet(const Json &args)
{
    PlaybackProfile profile = m_core.m_output != nullptr
        ? m_core.m_output->profile()
        : m_core.activePlaybackProfile();

    bool exclusive = profile.mode == "bit-perfect";
    if (nj::hasField(args, "exclusive")) {
        exclusive = nj::getBool(args, "exclusive", exclusive);
    } else if (nj::hasField(args, "mode")) {
        const std::string mode = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "mode")));
        if (mode == "bit-perfect" || mode == "exclusive") {
            exclusive = true;
        } else if (mode == "shared") {
            exclusive = false;
        } else {
            return makeError("audio-profile-set \"mode\" must be shared or bit-perfect",
                             "invalid-request");
        }
    }

    if (nj::hasField(args, "shared_sink") || nj::hasField(args, "sink")) {
        const std::string sink = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode((nj::hasField(args, "shared_sink")
            ? nj::getString(args, "shared_sink")
            : nj::getString(args, "sink"))));
        if (!sink.empty()) {
            profile.sharedSink = sink;
            if (!exclusive) profile.sink = sink;
        }
    }
    if (nj::hasField(args, "shared_software_volume") || nj::hasField(args, "software_volume")) {
        const bool swVol = nj::hasField(args, "shared_software_volume")
            ? nj::getBool(args, "shared_software_volume", true)
            : nj::getBool(args, "software_volume", true);
        profile.sharedSoftwareVolume = swVol;
        if (!exclusive) profile.softwareVolume = swVol;
    }
    if (nj::hasField(args, "shared_allow_resample") || nj::hasField(args, "allow_resample")) {
        const bool allowRes = nj::hasField(args, "shared_allow_resample")
            ? nj::getBool(args, "shared_allow_resample", false)
            : nj::getBool(args, "allow_resample", false);
        profile.sharedAllowResample = allowRes;
        if (!exclusive) profile.allowResample = allowRes;
    }
    if (nj::hasField(args, "shared_release_sink_on_pause") || nj::hasField(args, "release_sink_on_pause")) {
        const bool rel = nj::hasField(args, "shared_release_sink_on_pause")
            ? nj::getBool(args, "shared_release_sink_on_pause", true)
            : nj::getBool(args, "release_sink_on_pause", true);
        profile.sharedReleaseSinkOnPause = rel;
        if (!exclusive) profile.releaseSinkOnPause = rel;
    }
    if (nj::hasField(args, "read_ahead_mb")) {
        profile.readAheadMb = std::clamp(nj::getInt(args, "read_ahead_mb", profile.readAheadMb), 0, 1024);
    }
    if (nj::hasField(args, "stream_buffer_mb")) {
        profile.streamBufferMb = std::clamp(nj::getInt(args, "stream_buffer_mb", profile.streamBufferMb), 4, 512);
    }
    if (nj::hasField(args, "auto_release_exclusive")) {
        profile.autoReleaseExclusiveDevice = nj::getBool(args, "auto_release_exclusive", false);
    }
    if (nj::hasField(args, "auto_release_timeout_sec")) {
        profile.autoReleaseTimeoutSec = std::clamp(nj::getInt(args, "auto_release_timeout_sec", 15), 1, 600);
    }
    if (nj::hasField(args, "shared_endpoint_fallback")) {
        profile.sharedEndpointFallback = nj::getBool(args, "shared_endpoint_fallback", false);
    }
    if (nj::hasField(args, "shared_endpoint")) {
        const std::string ep = muzaiten::native::trimUnicode(nj::getString(args, "shared_endpoint"));
        if (ep.empty() || ep == "default") {
            profile.sharedEndpoint.clear();
            profile.sharedEndpointLabel.clear();
        } else {
            const std::string epStd = ep;
            profile.sharedEndpoint = epStd;
            profile.sharedEndpointLabel = epStd;
            if (m_core.m_playback != nullptr) {
                const std::string qsink = profile.sharedSink.empty() ? std::string("auto") : profile.sharedSink;
                for (const OutputEndpoint &oep : m_core.m_playback->sharedEndpoints(qsink)) {
                    if (oep.name == epStd && !oep.label.empty()) {
                        profile.sharedEndpointLabel = oep.label;
                        break;
                    }
                }
            }
        }
    }

    if (nj::hasField(args, "resample_rate")) {
        const int rate = nj::getInt(args, "resample_rate", -1);
        if (rate < 0 || rate > 768000) {
            return makeError("audio-profile-set \"resample_rate\" must be between 0 and 768000",
                             "invalid-request");
        }
        profile.sharedAllowResample = rate > 0;
        if (!exclusive) profile.allowResample = rate > 0;
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting("playback.resampleRate", std::to_string(rate));
        }
    }
    if (nj::hasField(args, "buffer_ms")) {
        const int bufferMs = nj::getInt(args, "buffer_ms", 0);
        if (bufferMs < 10 || bufferMs > 30000) {
            return makeError("audio-profile-set \"buffer_ms\" must be between 10 and 30000",
                             "invalid-request");
        }
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting("playback.bufferMs", std::to_string(bufferMs));
        }
    }
    if (nj::hasField(args, "replaygain_mode")) {
        const std::string rg = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "replaygain_mode")));
        if (rg != "off" && rg != "track"
            && rg != "album" && rg != "auto") {
            return makeError("audio-profile-set \"replaygain_mode\" must be off, track, album, or auto",
                             "invalid-request");
        }
        profile.replayGain = (rg != "off");
        if (profile.replayGain) profile.replayGainMode = rg;
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting("playback.replayGainMode", rg);
        }
    }
    if (nj::hasField(args, "replaygain_preamp_db")) {
        const double preamp = nj::getDouble(args, "replaygain_preamp_db", 0.0);
        if (!std::isfinite(preamp) || preamp < -24.0 || preamp > 24.0) {
            return makeError("audio-profile-set \"replaygain_preamp_db\" must be between -24 and 24",
                             "invalid-request");
        }
        profile.replayGainPreampDb = preamp;
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting("playback.replayGainPreampDb", std::format("{:.2f}", preamp));
        }
    }
    if (nj::hasField(args, "crossfade_ms")) {
        const int xfade = nj::getInt(args, "crossfade_ms", -1);
        if (xfade < 0 || xfade > 30000) {
            return makeError("audio-profile-set \"crossfade_ms\" must be between 0 and 30000",
                             "invalid-request");
        }
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting("playback.crossfadeMs", std::to_string(xfade));
        }
    }
    if (nj::hasField(args, "gapless")) {
        const bool gapless = nj::getBool(args, "gapless", true);
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting("playback.gapless", gapless ? "1" : "0");
        }
    }
    if (nj::hasField(args, "dsd_mode")) {
        const std::string dsd = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "dsd_mode")));
        if (dsd != "pcm" && dsd != "native"
            && dsd != "dop" && dsd != "auto") {
            return makeError("audio-profile-set \"dsd_mode\" must be pcm, native, dop, or auto",
                             "invalid-request");
        }
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting("playback.dsdMode", dsd);
        }
    }

    const std::string requestedDevice = nj::hasField(args, "device")
        ? muzaiten::native::trimUnicode(nj::getString(args, "device"))
        : (nj::hasField(args, "active_device")
               ? muzaiten::native::trimUnicode(nj::getString(args, "active_device"))
               : std::string{});
    const std::string requestedDirectDevice = nj::hasField(args, "direct_device")
        ? muzaiten::native::trimUnicode(nj::getString(args, "direct_device"))
        : std::string{};

    auto applyAndRespond = [this, profile, exclusive, requestedDevice, requestedDirectDevice](
                               const std::vector<AudioDeviceControl::DeviceState> &directDevices) mutable -> Json {
        const std::string directTarget = !requestedDirectDevice.empty()
            ? requestedDirectDevice
            : (exclusive ? requestedDevice : std::string{});
        if (!directTarget.empty() && directTarget != "default") {
            const std::string directTargetStd = directTarget;
            bool matched = false;
            for (const AudioDeviceControl::DeviceState &dev : directDevices) {
                if ((!dev.stableId.empty() && dev.stableId == directTargetStd)
                    || dev.hwPath == directTargetStd) {
                    profile.deviceId = dev.stableId;
                    profile.device = dev.hwPath;
                    profile.deviceLabel = dev.description;
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                profile.device = directTargetStd;
                profile.deviceId = directTarget.starts_with("hw:") ? std::string{} : directTargetStd;
                profile.deviceLabel = directTargetStd;
            }
        }
        if (exclusive) {
            profile.mode = "bit-perfect";
            profile.sink = "alsa";
            profile.softwareVolume = false;
            profile.allowResample = false;
            profile.releaseSinkOnPause = true;
        } else {
            profile = profile.toSharedMode();
            if (requestedDevice == "default") {
                profile.sharedEndpoint.clear();
                profile.sharedEndpointLabel.clear();
            } else if (!requestedDevice.empty()) {
                const std::string reqDevStd = requestedDevice;
                profile.sharedEndpoint = reqDevStd;
                profile.sharedEndpointLabel = reqDevStd;
                if (m_core.m_playback != nullptr) {
                    for (const OutputEndpoint &ep : m_core.m_playback->sharedEndpoints(profile.sink)) {
                        if (ep.name == reqDevStd && !ep.label.empty()) {
                            profile.sharedEndpointLabel = ep.label;
                            break;
                        }
                    }
                }
            }
        }

        if (m_core.m_output != nullptr) {
            m_core.m_output->applyProfile(profile);
        } else {
            m_core.setActivePlaybackProfile(profile);
            m_core.saveActivePlaybackProfile(profile);
        }
        publishDomainEvent("playback", {"audio_profile"},
                           Json{{"status", m_core.ipcStatus()}});
        return audioProfileJson(directDevices);
    };

    if (!AudioDeviceControl::toolingAvailable()) {
        return applyAndRespond({});
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return applyAndRespond({});
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    AudioDeviceControl::readSnapshot(
        ctx->token(), [ctx, sharedReply, applyAndRespond = std::move(applyAndRespond)](
                 const AudioDeviceControl::Snapshot &snap) mutable {
            const auto devs = AudioDeviceControl::enumerate(snap);
            const Json out = applyAndRespond(std::vector<AudioDeviceControl::DeviceState>(devs.begin(), devs.end()));
            if (*sharedReply) (*sharedReply)(out);
        });
    return Json::object();
}

Json RuntimeIpcV2::handleAudioDeviceTakeover(const Json &args)
{
    const std::string target = muzaiten::native::trimUnicode(nj::getString(args, "device"));
    if (target.empty()) {
        return makeError("audio-device-takeover requires a \"device\" id or hw path",
                         "invalid-request");
    }
    if (!AudioDeviceControl::toolingAvailable()) {
        return makeError("PipeWire device takeover tooling is unavailable.",
                         "unavailable");
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Audio device takeover cannot run synchronously.",
                         "busy");
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    AudioDeviceControl::readSnapshot(ctx->token(), [this, ctx, sharedReply, target](const AudioDeviceControl::Snapshot &snap) mutable {
        const std::string targetStd = target;
        const auto dev = AudioDeviceControl::findSelected(snap, targetStd, targetStd);
        if (!dev) {
            if (*sharedReply) (*sharedReply)(makeError("The selected audio device is unavailable.", "not-found"));
            return;
        }
        std::string err;
        if (!AudioDeviceControl::takeOver(*dev, &err)) {
            if (*sharedReply) (*sharedReply)(makeError(err.empty() ? "Could not take over audio device." : err, "device-error"));
            return;
        }
        publishDomainEvent("playback", {"audio_profile"},
                           Json{{"status", m_core.ipcStatus()}});
        auto ctx2 = std::make_shared<muzaiten::native::AliveGuard>();
        AudioDeviceControl::readSnapshot(ctx2->token(), [this, ctx2, sharedReply](const AudioDeviceControl::Snapshot &snap2) mutable {
            if (*sharedReply) {
                const auto devs = AudioDeviceControl::enumerate(snap2);
                (*sharedReply)(audioProfileJson(std::vector<AudioDeviceControl::DeviceState>(devs.begin(), devs.end())));
            }
        });
    });
    return Json::object();
}

Json RuntimeIpcV2::handleAudioDeviceRelease(const Json &args)
{
    const std::string target = muzaiten::native::trimUnicode(nj::getString(args, "device"));
    if (target.empty()) {
        if (m_core.m_output != nullptr) {
            m_core.m_output->releaseHeldOutputDevice();
        }
        publishDomainEvent("playback", {"audio_profile"},
                           Json{{"status", m_core.ipcStatus()}});
        return handleAudioProfileStatus();
    }
    if (!AudioDeviceControl::toolingAvailable()) {
        return makeError("PipeWire device release tooling is unavailable.",
                         "unavailable");
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Audio device release cannot run synchronously.",
                         "busy");
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    AudioDeviceControl::readSnapshot(ctx->token(), [this, ctx, sharedReply, target](const AudioDeviceControl::Snapshot &snap) mutable {
        const std::string targetStd = target;
        const auto dev = AudioDeviceControl::findSelected(snap, targetStd, targetStd);
        if (!dev) {
            if (*sharedReply) (*sharedReply)(makeError("The selected audio device is unavailable.", "not-found"));
            return;
        }
        std::string err;
        if (!AudioDeviceControl::release(*dev, -1, &err)) {
            if (*sharedReply) (*sharedReply)(makeError(err.empty() ? "Could not release audio device." : err, "device-error"));
            return;
        }
        publishDomainEvent("playback", {"audio_profile"},
                           Json{{"status", m_core.ipcStatus()}});
        auto ctx2 = std::make_shared<muzaiten::native::AliveGuard>();
        AudioDeviceControl::readSnapshot(ctx2->token(), [this, ctx2, sharedReply](const AudioDeviceControl::Snapshot &snap2) mutable {
            if (*sharedReply) {
                const auto devs = AudioDeviceControl::enumerate(snap2);
                (*sharedReply)(audioProfileJson(std::vector<AudioDeviceControl::DeviceState>(devs.begin(), devs.end())));
            }
        });
    });
    return Json::object();
}

Json RuntimeIpcV2::handlePlaybackResumeStatus()
{
    Json saved = Json::object();
    if (m_core.m_state != nullptr) {
        saved = nj::parseJsonObject(m_core.m_state->setting("playback.state")).value_or(Json::object());
    }
    const int queueIndex = nj::getInt(saved, "queueIndex", -1);
    const std::string trackPath = nj::getString(saved, "trackPath");
    const std::string trackPathStd = trackPath;
    const std::string state = nj::getString(saved, "state");
    const Json *posVal = nj::findField(saved, "positionMs");
    const std::int64_t positionMs = (posVal && posVal->is_string())
        ? parseInt64Or(nj::getStringOr(*posVal), 0)
        : nj::getInt64(saved, "positionMs", 0);
    const std::int64_t savedAt = nj::getInt64(saved, "savedAt", 0);
    const bool available = !trackPath.empty()
        && (state == "playing" || state == "paused");

    Track resolved;
    if (!trackPath.empty()) {
        if (m_core.m_player != nullptr) {
            const auto &q = m_core.m_player->queue();
            if (queueIndex >= 0 && static_cast<std::size_t>(queueIndex) < q.size()
                && q.at(static_cast<std::size_t>(queueIndex)).path == trackPathStd) {
                resolved = q.at(static_cast<std::size_t>(queueIndex));
            } else {
                for (const Track &t : q) {
                    if (t.path == trackPathStd) {
                        resolved = t;
                        break;
                    }
                }
            }
        }
        if (resolved.path.empty() && m_core.m_database != nullptr) {
            resolved = m_core.m_database->trackForPath(trackPathStd);
        }
        if (resolved.path.empty()) {
            resolved.path = trackPathStd;
            resolved.filename = fileName(trackPath);
            resolved.title = completeBaseName(trackPath);
        }
    }

    const std::string titleDisplay = resolved.title.empty() && !resolved.path.empty()
        ? resolved.filename
        : resolved.title;
    return Json{
        {"available", available},
        {"path", TrackJson::publicPath(trackPathStd)},
        {"title", titleDisplay},
        {"artist", resolved.artistName},
        {"album", resolved.albumTitle},
        {"position_sec", static_cast<double>(std::max<std::int64_t>(0, positionMs)) / 1000.0},
        {"duration_sec", static_cast<double>(std::max<std::int64_t>(0, resolved.durationMs)) / 1000.0},
        {"position_ms", static_cast<std::int64_t>(std::max<std::int64_t>(0, positionMs))},
        {"duration_ms", static_cast<std::int64_t>(std::max<std::int64_t>(0, resolved.durationMs))},
        {"queue_index", queueIndex},
        {"state", state},
        {"saved_at", static_cast<std::int64_t>(savedAt)},
        {"save_position", m_core.m_playbackStateKeeper == nullptr || m_core.m_playbackStateKeeper->savePositionEnabled()},
        {"restore_state", m_core.m_playbackStateKeeper == nullptr || m_core.m_playbackStateKeeper->restoreStateEnabled()},
        {"saved_queue_unlimited", m_core.m_queueSession && m_core.m_queueSession->savedQueueUnlimitedSetting()},
        {"radio_saved_queue_unlimited", m_core.m_queueSession && m_core.m_queueSession->radioSavedQueueUnlimitedSetting()},
        {"saved_queue_limit", m_core.m_state ? parseIntOr(m_core.m_state->setting(
            "queue.savedQueueLimit", "15"), 15) : 15},
        {"radio_saved_queue_limit", m_core.m_state ? parseIntOr(m_core.m_state->setting(
            "queue.radioSavedQueueLimit", "15"), 15) : 15},
    };
}

Json RuntimeIpcV2::handlePlaybackResumeApply(const Json &args)
{
    const std::string action = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "action")));
    if (action != "resume" && action != "dismiss" && action != "settings") {
        return makeError("playback-resume-apply requires \"action\" of resume, dismiss, or settings",
                         "invalid-request");
    }

    const auto applyLimit = [&](std::string_view key, const Json &current) {
        return nj::getInt(args, key, nj::getInt(current, key));
    };
    constexpr std::string_view regularLimit = "saved_queue_limit";
    constexpr std::string_view radioLimit = "radio_saved_queue_limit";
    constexpr std::string_view regularUnlimited = "saved_queue_unlimited";
    constexpr std::string_view radioUnlimited = "radio_saved_queue_unlimited";
    const bool changesLimits = nj::hasField(args, regularLimit) || nj::hasField(args, radioLimit)
        || nj::hasField(args, regularUnlimited) || nj::hasField(args, radioUnlimited);
    if (changesLimits) {
        for (const auto key : {regularLimit, radioLimit}) {
            if (nj::hasField(args, key) && (nj::getInt(args, key, -1) < 1 || nj::getInt(args, key, -1) > 10000)) {
                return makeError("Queue snapshot limits must be integers from 1 to 10000",
                                 "invalid-request");
            }
        }
        for (const auto key : {regularUnlimited, radioUnlimited}) {
            const Json *v = nj::findField(args, key);
            if (v && !v->is_boolean()) {
                return makeError("Unlimited queue snapshot flags must be booleans",
                                 "invalid-request");
            }
        }
        if (action != "settings" || !m_core.m_queueSession) {
            return makeError("Queue snapshot limits require the settings action",
                             "invalid-request");
        }
        const auto current = handlePlaybackResumeStatus();
        m_core.m_queueSession->applySavedQueueLimits(
            nj::getBool(args, regularUnlimited, nj::getBool(current, regularUnlimited)),
            nj::getBool(args, radioUnlimited, nj::getBool(current, radioUnlimited)),
            applyLimit(regularLimit, current), applyLimit(radioLimit, current));
    }
    if (m_core.m_playbackStateKeeper != nullptr
        && (nj::hasField(args, "save_position") || nj::hasField(args, "restore_state"))) {
        const bool savePos = nj::hasField(args, "save_position")
            ? nj::getBool(args, "save_position", m_core.m_playbackStateKeeper->savePositionEnabled())
            : m_core.m_playbackStateKeeper->savePositionEnabled();
        const bool restoreState = nj::hasField(args, "restore_state")
            ? nj::getBool(args, "restore_state", m_core.m_playbackStateKeeper->restoreStateEnabled())
            : m_core.m_playbackStateKeeper->restoreStateEnabled();
        m_core.m_playbackStateKeeper->setResumeSettings(savePos, restoreState);
    }

    if (action == "settings") {
        publishDomainEvent("playback", {"resume"});
        Json out = handlePlaybackResumeStatus();
        out["action"] = "settings";
        out["message"] = "Playback resume settings saved.";
        return out;
    }

    if (action == "dismiss") {
        if (m_core.m_playbackStateKeeper != nullptr) {
            m_core.m_playbackStateKeeper->invalidateResume();
        }
        if (m_core.m_state != nullptr) {
            m_core.m_state->removeSetting("playback.state");
        }
        publishDomainEvent("playback", {"resume"});
        return Json{
            {"action", "dismiss"},
            {"available", false},
        };
    }

    // action == "resume"
    Json saved = Json::object();
    if (m_core.m_state != nullptr) {
        saved = nj::parseJsonObject(m_core.m_state->setting("playback.state")).value_or(Json::object());
    }
    const std::string trackPath = nj::getString(saved, "trackPath");
    const std::string trackPathStd = trackPath;
    const std::string state = nj::getString(saved, "state");
    const int savedIdx = nj::getInt(saved, "queueIndex", -1);
    const Json *posVal = nj::findField(saved, "positionMs");
    const std::int64_t positionMs = (posVal && posVal->is_string())
        ? parseInt64Or(nj::getStringOr(*posVal), 0)
        : nj::getInt64(saved, "positionMs", 0);
    if (trackPath.empty() || (state != "playing" && state != "paused")) {
        return makeError("No saved playback state is available to resume", "unavailable");
    }
    if (m_core.m_player == nullptr) {
        return makeError("Player is unavailable", "unavailable");
    }

    int targetIdx = -1;
    const auto &q = m_core.m_player->queue();
    if (savedIdx >= 0 && static_cast<std::size_t>(savedIdx) < q.size()
        && q.at(static_cast<std::size_t>(savedIdx)).path == trackPathStd) {
        targetIdx = savedIdx;
    } else {
        for (std::size_t i = 0; i < q.size(); ++i) {
            if (q.at(i).path == trackPathStd) {
                targetIdx = static_cast<int>(i);
                break;
            }
        }
    }
    if (targetIdx < 0) {
        Track track = m_core.m_database != nullptr ? m_core.m_database->trackForPath(trackPathStd) : Track{};
        if (track.path.empty() && pathExists(trackPath)) {
            track.path = trackPathStd;
            track.filename = fileName(trackPath);
            track.title = completeBaseName(trackPath);
        }
        if (track.path.empty()) {
            return makeError("Saved track is no longer available", "not-found");
        }
        m_core.m_player->appendTracks({track});
        targetIdx = static_cast<int>(m_core.m_player->queue().size()) - 1;
    }

    const bool playing = state == "playing"
        && !m_core.m_player->queue().at(static_cast<std::size_t>(targetIdx)).hasServiceSource();
    if (m_core.m_playbackStateKeeper != nullptr) {
        m_core.m_playbackStateKeeper->resumeAt(targetIdx, std::max<std::int64_t>(0, positionMs), playing, 0,
                                                PlaybackStateKeeper::savedListenState(saved));
    } else {
        m_core.m_player->playAt(targetIdx, false, !playing);
        if (positionMs > 0) m_core.m_player->seekTo(positionMs);
    }
    publishDomainEvent("playback", {"resume"});
    return Json{
        {"action", "resume"},
        {"resumed", true},
        {"path", TrackJson::publicPath(trackPathStd)},
        {"position_sec", static_cast<double>(std::max<std::int64_t>(0, positionMs)) / 1000.0},
        {"status", m_core.ipcStatus()},
    };
}

Json RuntimeIpcV2::handleShufflePercent(const Json &args)
{
    if (!nj::hasField(args, "library_percent") && !nj::hasField(args, "radio_percent")) {
        return makeError("shuffle-percent needs \"library_percent\" and/or \"radio_percent\"",
                         "invalid-request");
    }
    if (nj::hasField(args, "library_percent")) {
        const int pct = std::clamp(nj::getInt(args, "library_percent", 20), 0, 100);
        m_core.m_player->setLibraryShufflePercent(pct);
    }
    if (nj::hasField(args, "radio_percent")) {
        const int pct = std::clamp(nj::getInt(args, "radio_percent", 80), 0, 100);
        m_core.m_player->setRadioShufflePercent(pct);
    }
    return Json{
        {"status", m_core.ipcStatus()},
        {"library_shuffle_percent", m_core.m_player->libraryShufflePercent()},
        {"radio_shuffle_percent", m_core.m_player->radioShufflePercent()},
    };
}

// ============================================================================
// 5. Playlists & Auto-saved Queue Snapshots
// ============================================================================


namespace {

Json queueSnapshotsListReply(const Json &root)
{
    Json savedArr = Json::array();
    Json backlogArr = Json::array();
    Json radioArr = Json::array();
    Json allArr = Json::array();
    std::unordered_set<std::string> seenAutoIds;
    int ordinal = 1;

    const auto appendEntry = [&](const Json &snap, const std::string &kind, Json &bucket, bool dedupeById) {
        if (!snap.is_object() || snap.empty()) return;
        const std::string id = nj::getString(snap, "id");
        if (dedupeById && !id.empty()) {
            if (seenAutoIds.contains(id)) return;
            seenAutoIds.insert(id);
        }
        const Json entry = normalizeSnapshotEntry(snap, kind, ordinal++);
        bucket.push_back(entry);
        allArr.push_back(entry);
    };

    for (const auto &v : nj::getArrayOrEmpty(root, "saved")) {
        if (v.is_object()) appendEntry(v, "saved", savedArr, /*dedupeById=*/false);
    }
    const Json previous = nj::getObjectOrEmpty(root, "previous");
    if (!previous.empty()) {
        const bool isRadio = muzaiten::native::trimUnicode(nj::getString(previous, "source")) == "radio";
        appendEntry(previous, isRadio ? "radio_backlog" : "previous",
                    isRadio ? radioArr : backlogArr, /*dedupeById=*/true);
    }
    for (const auto &v : nj::getArrayOrEmpty(root, "backlog")) {
        if (!v.is_object()) continue;
        const bool isRadio = muzaiten::native::trimUnicode(nj::getString(v, "source")) == "radio";
        appendEntry(v, isRadio ? "radio_backlog" : "backlog",
                    isRadio ? radioArr : backlogArr, /*dedupeById=*/true);
    }
    for (const auto &v : nj::getArrayOrEmpty(root, "regular")) {
        if (v.is_object()) appendEntry(v, "regular", backlogArr, /*dedupeById=*/true);
    }
    for (const auto &v : nj::getArrayOrEmpty(root, "radioBacklog")) {
        if (v.is_object()) appendEntry(v, "radio_backlog", radioArr, /*dedupeById=*/true);
    }
    for (const auto &v : nj::getArrayOrEmpty(root, "radio")) {
        if (v.is_object()) appendEntry(v, "radio", radioArr, /*dedupeById=*/true);
    }
    return Json{
        {"saved", std::move(savedArr)},
        {"backlog", std::move(backlogArr)},
        {"radio_backlog", std::move(radioArr)},
        {"snapshots", std::move(allArr)},
    };
}

Json readQueueSnapshotsList(LibraryReader::Stores &stores)
{
    if (!stores.selectedCatalogue) return makeError("Queue store is unavailable");
    const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
    if (!core) return makeError(core.error().detail);
    const auto root = QueueSession::snapshotSummaries(*core);
    return root ? queueSnapshotsListReply(*root) : makeError(root.error().detail);
}

} // namespace

Json RuntimeIpcV2::handleQueueSnapshotsList()
{
    if (!m_core.m_selectedHistory) {
        return queueSnapshotsListReply(m_core.m_queueSession ? m_core.m_queueSession->loadQueueSnapshotsRoot() : Json::object());
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(ctx->token(), 1, readQueueSnapshotsList,
        [ctx, reply = std::move(reply), finalize = m_core.m_ipcDeferredFinalizer](Async::Result<Json> result) {
            Json payload = result.ok() && result.value
                ? std::move(*result.value)
                : makeError(result.error.message.empty() ? "Saved queues read failed" : result.error.message);
            reply(finalize ? finalize(std::move(payload)) : std::move(payload));
        });
    return Json::object();
}

Json RuntimeIpcV2::handleQueueSnapshotTracks(const Json &args)
{
    if (m_core.m_queueSession == nullptr) {
        return makeError("Queue session is unavailable");
    }
    const std::string key = nj::getString(args, "key");
    if (key.empty()) {
        return makeError("queue-snapshot-tracks requires \"key\"", "invalid-request");
    }
    const int offset = parseClampedInt(args, "offset", 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, "limit", kDefaultSnapshotLimit, 0, kMaxCollectionLimit);

    const Json root = m_core.m_queueSession->loadQueueSnapshotsRoot();
    Json found = Json::object();
    std::string foundKind;
    int foundOrdinal = 1;
    int ordinal = 1;

    const auto matchesKey = [&key](const Json &snap) {
        if (!snap.is_object() || snap.empty()) return false;
        return nj::getString(snap, "key") == key
            || nj::getString(snap, "id") == key
            || compositeSnapshotKey(snap) == key;
    };
    const auto inspect = [&](const Json &snap, const std::string &kind) -> bool {
        if (!snap.is_object() || snap.empty()) return false;
        const int curOrd = ordinal++;
        if (matchesKey(snap)) {
            found = snap;
            foundKind = kind;
            foundOrdinal = curOrd;
            return true;
        }
        return false;
    };

    bool matched = false;
    for (const auto &v : nj::getArrayOrEmpty(root, "saved")) {
        if (v.is_object() && inspect(v, "saved")) { matched = true; break; }
    }
    if (!matched) {
        const Json previous = nj::getObjectOrEmpty(root, "previous");
        if (!previous.empty()) {
            const bool isRadio = muzaiten::native::trimUnicode(nj::getString(previous, "source")) == "radio";
            matched = inspect(previous, isRadio ? "radio_backlog" : "previous");
        }
    }
    if (!matched) {
        for (const auto &v : nj::getArrayOrEmpty(root, "backlog")) {
            if (!v.is_object()) continue;
            const bool isRadio = muzaiten::native::trimUnicode(nj::getString(v, "source")) == "radio";
            if (inspect(v, isRadio ? "radio_backlog" : "backlog")) {
                matched = true;
                break;
            }
        }
    }
    if (!matched) {
        for (const auto &v : nj::getArrayOrEmpty(root, "regular")) {
            if (v.is_object() && inspect(v, "regular")) { matched = true; break; }
        }
    }
    if (!matched) {
        for (const auto &v : nj::getArrayOrEmpty(root, "radioBacklog")) {
            if (v.is_object() && inspect(v, "radio_backlog")) { matched = true; break; }
        }
    }
    if (!matched) {
        for (const auto &v : nj::getArrayOrEmpty(root, "radio")) {
            if (v.is_object() && inspect(v, "radio")) { matched = true; break; }
        }
    }
    if (!matched) {
        return makeError("Queue snapshot not found", "not-found");
    }

    if (m_core.m_selectedHistory && !m_core.m_queueSession->loadSnapshotTracks(found))
        return makeError("Queue snapshot not found", "not-found");
    const Json normalized = normalizeSnapshotEntry(found, foundKind, foundOrdinal);
    const Json rawTracks = nj::getArrayOrEmpty(found, "tracks");
    const int total = static_cast<int>(rawTracks.size());
    const auto [start, end] = computeCollectionSlice(total, offset, limit);

    std::vector<Track> tracks;
    tracks.reserve(static_cast<std::ptrdiff_t>(end - start));
    bool hasExtensionTracks = false;
    for (int i = start; i < end; ++i) {
        const Json &rawItem = rawTracks[static_cast<std::size_t>(i)];
        const Json obj = rawItem.is_object() ? rawItem : Json::object();
        Track track = QueueSession::snapshotTrackFromJson(obj);
        if (track.durationMs <= 0) {
            if (const Json *durVal = nj::findField(obj, "durationMs"); durVal && durVal->is_number()) {
                track.durationMs = nj::getInt64Or(*durVal, 0);
            }
        }
        if (track.hasServiceSource() || isExtensionMedia(track.path)) {
            hasExtensionTracks = true;
        }
        tracks.push_back(std::move(track));
    }
    if (hasExtensionTracks) {
        m_core.hydrateExtensionTracks(tracks);
    }

    const int current = nj::getInt(normalized, "current_index", -1);
    const int playNextEnd = std::clamp(nj::getInt(found, "playNextInsertIndex", -1), -1, total);
    const auto preferences = m_core.corePreferencesForTracks(tracks);
    Json tracksOut = Json::array();
    for (int i = 0; i < static_cast<int>(tracks.size()); ++i) {
        const auto &track = tracks.at(i);
        auto json = serializeTrack(track, start + i, preferences);
        addQueueTrackIndicators(json, track, start + i, current, playNextEnd);
        tracksOut.push_back(std::move(json));
    }
    return Json{
        {"key", nj::getString(normalized, "key")},
        {"name", nj::getString(normalized, "name")},
        {"kind", nj::getString(normalized, "kind")},
        {"saved_at", nj::getValue(normalized, "saved_at")},
        {"current_index", current},
        {"play_next_insert_index", playNextEnd},
        {"total_count", total},
        {"offset", start},
        {"limit", limit},
        {"has_more", end < total},
        {"tracks", std::move(tracksOut)},
    };
}

Json RuntimeIpcV2::handleQueueSnapshotRestore(const Json &args)
{
    if (m_core.m_queueSession == nullptr) return makeError("Queue session is unavailable");
    const std::string key = nj::getString(args, "key");
    if (key.empty()) {
        return makeError("queue-snapshot-restore requires \"key\"", "invalid-request");
    }
    const Json snap = m_core.m_queueSession->queueSnapshotByKey(key);
    if (!snap.is_object() || snap.empty()) {
        return makeError("Queue snapshot not found", "not-found");
    }
    const int playIndex = nj::getInt(args, "play_index", std::max(0, nj::getInt(snap, "index", 0)));
    if (!m_core.m_queueSession->restoreSnapshot(snap, key, playIndex)) {
        return makeError("The saved queue could not be restored. Its songs are not available.",
                         "unavailable");
    }
    return Json{
        {"restored", true},
        {"key", key},
        {"status", m_core.ipcStatus()},
        {"revision", static_cast<std::int64_t>(m_core.m_player->queueRevision())},
    };
}

Json RuntimeIpcV2::handleQueueSnapshotSaveAs(const Json &args)
{
    if (m_core.m_queueSession == nullptr) return makeError("Queue session is unavailable");
    const std::string name = muzaiten::native::trimUnicode(nj::getString(args, "name"));
    if (name.empty()) {
        return makeError("queue-snapshot-save-as requires a non-empty \"name\"",
                         "invalid-request");
    }
    if (m_core.m_player == nullptr || m_core.m_player->queue().empty()) {
        return makeError("Queue is empty", "empty-queue");
    }
    m_core.m_queueSession->saveCurrentQueueAs(name);
    return Json{
        {"saved", true},
        {"name", name},
    };
}

Json RuntimeIpcV2::handleQueueSnapshotsRemove(const Json &args)
{
    if (m_core.m_queueSession == nullptr) return makeError("Queue session is unavailable");
    std::vector<std::string> keys;
    for (const auto &v : nj::getArrayOrEmpty(args, "keys")) {
        if (v.is_string()) {
            const std::string s = nj::getStringOr(v);
            if (!s.empty()) keys.push_back(s);
        }
    }
    if (keys.empty()) {
        return makeError("queue-snapshots-remove requires a non-empty \"keys\" array",
                         "invalid-request");
    }
    const int removed = m_core.m_queueSession->removeSnapshots(keys);
    return Json{{"removed", removed}};
}

// ============================================================================
// 6. Files
// ============================================================================


Json RuntimeIpcV2::handleRateAlbum(const Json &args)
{
    const std::string albumArtist = nj::getString(args, "album_artist");
    const std::string albumTitle = nj::getString(args, "album_title");
    const std::string releaseId = nj::getString(args, "release");
    const bool clear = nj::getBool(args, "clear", false);
    int rating = -1;
    if (!clear) {
        rating = nj::hasField(args, "rating")
            ? nj::getInt(args, "rating", -1)
            : nj::getInt(args, "rating0To100", -1);
        if (rating < 0 || rating > 100) {
            return makeError("rate-album needs a rating in 0..100 or \"clear\": true",
                             "invalid-request");
        }
    }

    if (m_core.m_selectedHistory && m_core.m_ratingSyncService != nullptr) {
        if (releaseId.empty() && (albumArtist.empty() || albumTitle.empty())) {
            return makeError("rate-album requires \"release\" or \"album_artist\" and \"album_title\"",
                             "invalid-request");
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError("Deferred IPC reply is unavailable");
        }
        auto submitRelease = [this, albumArtist, albumTitle, rating, clear, reply = std::move(reply)](const std::string &subject) mutable {
            if (subject.empty()) {
                reply(makeError("No Core release found for this album", "not-found"));
                return;
            }
            m_core.m_ratingSyncService->editPersonalAnnotation(
                subject, {}, rating, std::nullopt,
                [this, subject, albumArtist, albumTitle, rating, clear, reply = std::move(reply)](std::string editId, std::string error) mutable {
                    if (!error.empty()) {
                        reply(makeError(error));
                        return;
                    }
                    ++m_libraryRevision;
                    publishDomainEvent("library", {"album_rating"});
                    reply(Json{
                        {"release", subject},
                        {"album_artist", albumArtist},
                        {"album_title", albumTitle},
                        {"rating", clear ? Rating::unset : rating},
                        {"cleared", clear},
                        {"edit_id", editId},
                    });
                });
        };
        if (!releaseId.empty()) {
            submitRelease(releaseId);
            return Json::object();
        }
        LibraryReader::CatalogueQuery q;
        q.page = LibraryReader::CatalogueQuery::Page::Albums;
        q.artist = albumArtist;
        q.showPlaceholders = false;
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->localCatalogue(
            ctx->token(), 1, std::move(q),
            [ctx, albumTitle, submitRelease = std::move(submitRelease)](Async::Result<LibraryReader::CatalogueRows> res) mutable {
                std::string matchedRelease;
                if (res.ok() && res.value) {
                    const std::string albumTitleStd = albumTitle;
                    for (const Album &a : res.value->albums) {
                        if (a.title == albumTitleStd && a.browseId.starts_with("release_")) {
                            matchedRelease = a.browseId;
                            break;
                        }
                    }
                }
                submitRelease(matchedRelease);
            });
        return Json::object();
    }

    if (albumArtist.empty() || albumTitle.empty()) {
        return makeError("rate-album requires \"album_artist\" and \"album_title\"",
                         "invalid-request");
    }
    if (m_core.m_database == nullptr) return makeError("Library database is unavailable");
    const bool ok = clear
        ? m_core.m_database->clearUserAlbumRating(albumArtist, albumTitle)
        : m_core.m_database->setUserAlbumRating(albumArtist, albumTitle, rating);
    if (!ok) {
        return makeError(std::format("rate-album failed: {}", m_core.m_database->lastError()));
    }
    ++m_libraryRevision;
    publishDomainEvent("library", {"album_rating"});
    return Json{
        {"album_artist", albumArtist},
        {"album_title", albumTitle},
        {"rating", clear ? Rating::unset : rating},
        {"cleared", clear},
    };
}

Json RuntimeIpcV2::handleTrackFlagsGet(const Json &args)
{
    const Json pathsArr = nj::getArrayOrEmpty(args, "paths");
    if (pathsArr.empty()) {
        return Json{{"flags", Json::object()}};
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    const auto sources = m_core.radioSources();
    std::vector<Track> tracks;
    std::vector<std::string> requestedPaths;
    tracks.reserve(static_cast<std::ptrdiff_t>(pathsArr.size()));
    requestedPaths.reserve(static_cast<std::ptrdiff_t>(pathsArr.size()));
    for (const auto &v : pathsArr) {
        const std::string p = nj::getStringOr(v);
        if (p.empty()) continue;
        requestedPaths.push_back(p);
        Track t = m_core.ipcPathTrack(sources, p);
        if (t.path.empty()) t.path = p;
        tracks.push_back(std::move(t));
    }

    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->trackFlags(
        ctx->token(), 1, std::move(tracks),
        [ctx, requestedPaths = std::move(requestedPaths), reply = std::move(reply)](
            Async::Result<LibraryReader::TrackFlagBatch> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.empty() ? "Track flags lookup failed"
                                                          : res.error.message));
                return;
            }
            Json flagsObj = Json::object();
            for (const std::string &p : requestedPaths) {
                const auto f = mapValue(*res.value, p);
                flagsObj[p] = Json{
                    {"never_radio", f.neverRadio},
                    {"no_learn", f.noLearn},
                };
            }
            reply(Json{{"flags", std::move(flagsObj)}});
        });
    return Json::object();
}

Json RuntimeIpcV2::handleTrackFlagsSet(const Json &args)
{
    const std::string flag = muzaiten::native::trimUnicode(nj::getString(args, "flag"));
    if (flag != "never_radio" && flag != "no_learn") {
        return makeError("track-flags-set \"flag\" must be never_radio or no_learn",
                         "invalid-request");
    }
    const Json *onVal = nj::findField(args, "on");
    if (!onVal || !onVal->is_boolean()) {
        return makeError("track-flags-set needs boolean \"on\"", "invalid-request");
    }
    const bool on = onVal->get<bool>();
    const Json pathsArr = nj::getArrayOrEmpty(args, "paths");
    if (pathsArr.empty()) {
        return makeError("track-flags-set requires a non-empty \"paths\" array",
                         "invalid-request");
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    std::vector<AppCore::TrackFlagEdit> edits;
    edits.reserve(static_cast<std::ptrdiff_t>(pathsArr.size()));
    for (const auto &v : pathsArr) {
        const std::string p = nj::getStringOr(v);
        if (p.empty()) continue;
        AppCore::TrackFlagEdit edit;
        edit.path = p;
        edit.on = on;
        edits.push_back(std::move(edit));
    }

    m_core.setTrackFlagsForSongsAsync(
        flag, edits,
        [this, flag, on, reply = std::move(reply)](std::vector<AppCore::TrackFlagEditResult> results) mutable {
            Json arr = Json::array();
            for (const auto &r : results) {
                arr.push_back(Json{
                    {"path", r.path},
                    {"ok", r.ok},
                    {"changed_paths", nj::toJsonStringArray(r.changedPaths)},
                });
            }
            ++m_libraryRevision;
            publishDomainEvent("library", {"track_flags"});
            reply(Json{
                {"flag", flag},
                {"on", on},
                {"results", std::move(arr)},
            });
        });
    return Json::object();
}

// ============================================================================
// 9. Extensions Catalogue
// ============================================================================


Json RuntimeIpcV2::radioStatusJson() const
{
    Json profilesArr = Json::array();
    const std::string activeProfile = m_core.activeRadioProfile().name;
    for (const RadioProfile &p : m_core.radioProfiles()) {
        profilesArr.push_back(Json{
            {"name", p.name},
            {"active", p.name == activeProfile},
            {"created_at", p.createdAtUtc},
            {"modified_at", p.modifiedAtUtc},
        });
    }

    Json tasteSeedsArr = Json::array();
    std::map<std::string, TasteProfile> seeds;
    std::string seedErr;
    if (TasteProfiles::load(&seeds, &seedErr)) {
        for (const auto &[k, v] : seeds) {
            tasteSeedsArr.push_back(k);
        }
    }

    Json seedPaths = Json::array();
    for (const std::string &p : m_core.m_radioSessionSeedPaths) {
        seedPaths.push_back(TrackJson::publicPath(p));
    }

    return Json{
        {"active", m_core.m_player != nullptr && m_core.m_player->radioActive()},
        {"loading", m_core.radioLoading()},
        {"kind", m_core.m_radioSessionKind},
        {"seed", Json{
            {"path", TrackJson::publicPath(m_core.m_radioSessionSeedPath)},
            {"paths", std::move(seedPaths)},
            {"artist", m_core.m_radioSessionArtistName},
            {"taste_seed", m_core.activeTasteSeedName()},
        }},
        {"exploration", m_core.radioExploration()},
        {"batch_size", m_core.radioBatchSize()},
        {"refill_threshold", m_core.radioRefillThreshold()},
        {"anchor_mode", m_core.radioAnchorMode()},
        {"adventurous", m_core.radioAdventurous()},
        {"active_profile", activeProfile},
        {"profiles", std::move(profilesArr)},
        {"taste_seeds", std::move(tasteSeedsArr)},
    };
}

Json RuntimeIpcV2::handleRadioStatus()
{
    return radioStatusJson();
}

Json RuntimeIpcV2::handleRadioToggle(const Json &args)
{
    if (m_core.m_player != nullptr && m_core.m_player->radioActive()) {
        m_core.stopRadio();
        Json out = radioStatusJson();
        out["action"] = "stopped";
        return out;
    }

    const std::string artist = muzaiten::native::trimUnicode(nj::getString(args, "artist"));
    if (!artist.empty()) {
        const bool accepted = m_core.startArtistRadio(artist);
        if (!accepted) {
            return makeError("Artist radio could not be started", "unknown-artist");
        }
        Json out = radioStatusJson();
        out["action"] = "started";
        return out;
    }

    std::vector<std::string> seedPaths;
    if (const Json *seedsVal = nj::findField(args, "seed_paths"); seedsVal && seedsVal->is_array()) {
        for (const auto &v : *seedsVal) {
            const std::string p = nj::getStringOr(v);
            if (!p.empty()) seedPaths.push_back(p);
        }
    }
    if (seedPaths.empty() && m_core.m_player != nullptr) {
        const std::string cur = m_core.m_player->currentTrack().path;
        if (!cur.empty()) seedPaths.push_back(cur);
    }
    if (seedPaths.empty()) {
        return makeError("radio-toggle needs \"seed_paths\", \"artist\", or a current track",
                         "unavailable");
    }
    const bool started = m_core.startRadio(seedPaths);
    if (!started) {
        return makeError("Radio could not be started from the supplied seed",
                         "unknown-track");
    }
    Json out = radioStatusJson();
    out["action"] = "started";
    return out;
}

Json RuntimeIpcV2::handleExtensionRadioStart(const Json &args, const std::string &actor)
{
    const auto *track = navigationTrack(args);
    const auto session = track && m_core.m_extensions
        ? m_core.m_extensions->readyTrackSession(*track, "radio") : std::nullopt;
    if (!session)
        return makeError("Extension radio is unavailable for this track", "unavailable");
    if (nj::getObjectOrEmpty(args, "target") != trackSessionJson(*session))
        return makeError("Extension radio target is stale", "stale_connection");
    return m_core.beginServiceRadioStart(*session, *track, actor);
}

Json RuntimeIpcV2::handleQueueRadioCancel(const Json &args)
{
    std::optional<std::uint64_t> id;
    if (const Json *idVal = nj::findField(args, "id"); idVal != nullptr && !idVal->is_null()) {
        if (idVal->is_number_integer() || idVal->is_number_unsigned()) {
            const std::int64_t raw = nj::getInt64(args, "id", 0);
            if (raw <= 0) return makeError("Radio request id must be positive", "invalid-request");
            id = static_cast<std::uint64_t>(raw);
        } else if (idVal->is_string()) {
            const std::string &s = idVal->get_ref<const std::string &>();
            std::uint64_t parsed = 0;
            const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), parsed);
            if (ec != std::errc{} || ptr != s.data() + s.size() || parsed == 0) {
                return makeError("Radio request id must be a positive integer", "invalid-request");
            }
            id = parsed;
        } else {
            return makeError("Radio request id must be a positive integer", "invalid-request");
        }
    }
    return m_core.cancelPendingServiceRadioStart(id);
}

Json RuntimeIpcV2::handleRadioRefresh(const Json &args)
{
    if (m_core.m_player == nullptr) return makeError("Player is unavailable");
    int targetRow = m_core.m_player->queueIndex();
    if (nj::hasField(args, "occurrence_id")) {
        const std::string occ = nj::getString(args, "occurrence_id");
        targetRow = m_core.m_player->indexOfOccurrence(occ);
        if (targetRow < 0) {
            return makeError("Target queue occurrence was not found", "not-found");
        }
    } else if (nj::hasField(args, "row")) {
        targetRow = nj::getInt(args, "row", -1);
    }
    if (targetRow < 0 || static_cast<std::size_t>(targetRow) >= m_core.m_player->queue().size()) {
        return makeError("Target queue row is out of bounds", "not-found");
    }
    const bool refreshed = m_core.refreshRadioPicksBelow(targetRow);
    return Json{
        {"refreshed", refreshed},
        {"row", targetRow},
        {"status", m_core.ipcStatus()},
    };
}

Json RuntimeIpcV2::handleRadioConfigSet(const Json &args)
{
    const bool persist = nj::getBool(args, "persist", true);
    if (nj::hasField(args, "exploration")) {
        m_core.setRadioExploration(nj::getInt(args, "exploration", m_core.radioExploration()), persist);
    }
    if (nj::hasField(args, "batch_size")) {
        m_core.setRadioBatchSize(nj::getInt(args, "batch_size", m_core.radioBatchSize()));
    }
    if (nj::hasField(args, "refill_threshold")) {
        m_core.setRadioRefillThreshold(nj::getInt(args, "refill_threshold", m_core.radioRefillThreshold()));
    }
    if (nj::hasField(args, "anchor_mode")) {
        m_core.setRadioAnchorMode(nj::getString(args, "anchor_mode"));
    }
    if (nj::hasField(args, "adventurous")) {
        m_core.setRadioAdventurous(nj::getBool(args, "adventurous"));
    }
    publishDomainEvent("radio", {"config"});
    return radioStatusJson();
}


Json RuntimeIpcV2::handleRatingTagsSync(const Json &args)
{
    auto *service = m_core.m_ratingSyncService;
    if (!service) return makeError("Rating tag sync is unavailable");
    const auto scope = nj::getString(args, "scope");
    if (scope != "track" && scope != "artist" && scope != "all") {
        return makeError("Choose track, artist, or all", "invalid-request");
    }
    if (service->isolated()) {
        return Json{{"review_required", true}};
    }
    if (scope == "track") {
        if (!m_core.m_player || m_core.m_player->currentTrack().path.empty()) {
            return makeError("There is no current track", "not-found");
        }
        service->syncCurrentTrack();
    } else if (scope == "artist") {
        const auto artist = muzaiten::native::trimUnicode(nj::getString(args, "artist"));
        if (artist.empty()) return makeError("Choose an artist", "invalid-request");
        service->syncArtist(artist);
    } else {
        service->syncAll();
    }
    return Json{{"requested", true}, {"running", service->running()}};
}

Json RuntimeIpcV2::handleRatingReview(const Json &args, bool resolve)
{
    auto *service = m_core.m_ratingSyncService;
    if (!service || !service->isolated()) return makeError("Core rating review is unavailable");
    const auto action = nj::getString(args, "action");
    const auto token = nj::getString(args, "token");
    const auto recording = nj::getString(args, "recording");
    const auto path = nj::getString(args, "path");
    const auto split = nj::getString(args, "split");
    const auto before = nj::getInt64(args, "before", 0);
    const bool splitAction = resolve && action == "split_recording";
    if (resolve && !splitAction && (token.empty() || (action != "apply" && action != "keep_file"))) {
        return makeError("Choose a current review item and action", "invalid-request");
    }
    if (splitAction && nj::getString(args, "link").empty()) {
        return makeError("Choose a recording match to split", "invalid-request");
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    if (splitAction) {
        service->splitRecording(nj::getString(args, "link"),
            [send](std::string id, std::string error) {
                if (*send) (*send)(error.empty() ? Json{{"split", id}}
                                                 : makeError(error, "rating-review-error"));
            });
        return Json::object();
    }

    const auto finish = [service, send, token, resolve, action, path, recording]
        (std::string subject, std::vector<muzaiten::domain::RatingReviewRow> rows,
         std::vector<muzaiten::domain::RatingSplitChoice> splits, std::string error) {
        if (!*send) return;
        if (!error.empty()) return (*send)(makeError(error, "rating-review-error"));
        if (resolve) {
            const auto row = std::ranges::find_if(rows, [&](const auto &entry) { return reviewToken(entry) == token; });
            const bool apply = action == "apply";
            if (row == rows.end() || !canResolveRatingRow(*row, apply)) {
                return (*send)(makeError("The rating review item changed", "stale-precondition"));
            }
            service->resolve(*row, apply, [send](std::string failure) {
                if (*send) (*send)(failure.empty() ? Json{{"resolved", true}}
                                                    : makeError(failure, "rating-review-error"));
            });
            return;
        }
        Json items = Json::array();
        Json choices = Json::array();
        for (const auto &row : rows) items.push_back(ratingReviewRowJson(row));
        for (const auto &choice : splits) {
            choices.push_back(Json{
                {"link", choice.link},
                {"left", choice.left},
                {"right", choice.right},
                {"split", choice.split},
            });
        }
        Json out = {
            {"items", std::move(items)},
            {"splits", std::move(choices)},
            {"recording", subject},
        };
        if (path.empty() && recording.empty() && !rows.empty()) {
            out["before"] = static_cast<std::int64_t>(rows.back().target.id);
        }
        (*send)(std::move(out));
    };
    if (!recording.empty() || !path.empty()) {
        Track track;
        track.path = path;
        service->reviewRecording(std::move(track), recording,
            split.empty() ? std::nullopt : std::optional(split), finish);
    } else {
        service->review(before > 0 ? std::optional<std::int64_t>(before) : std::nullopt,
            [finish](auto rows, auto error) { finish({}, std::move(rows), {}, std::move(error)); });
    }
    return Json::object();
}

Json RuntimeIpcV2::handlePersonalAnnotation(const Json &args, bool resolve, bool clearRating)
{
    using namespace muzaiten::domain;
    auto recording = nj::getString(args, "recording");
    auto path = nj::getString(args, "path");
    const auto connection = nj::getString(args, "extension_connection_id");
    if (!resolve && recording.empty() && isExtensionMedia(path)) {
        const auto track = findCachedExtensionTrack(path, connection);
        if (track && track->localCatalogue) recording = track->localCatalogue->recording;
        if (recording.empty() && m_core.m_player) {
            const std::string pathStd = path;
            const std::string connStd = connection;
            for (const auto &row : m_core.m_player->queue()) {
                if (row.path == pathStd && row.extensionConnectionId == connStd && row.localCatalogue) {
                    recording = row.localCatalogue->recording;
                    break;
                }
            }
        }
        path.clear();
    }
    if ((!recording.starts_with("recording_") && (resolve || path.empty()))
        || !m_core.m_catalogueOwner || !m_core.m_ratingSyncService) {
        return makeError("Choose an accepted Core recording", "invalid-request");
    }

    const auto kind = nj::getString(args, "kind");
    const Json *value = nj::findField(args, "value");
    const bool preference = kind == "preference";
    const Json *heads = nj::findField(args, "expected_heads");
    const bool valueValid = value && (preference
        ? (value->is_null() || (value->is_string()
            && (nj::getStringOr(*value) == "like" || nj::getStringOr(*value) == "dislike")))
        : (value->is_null() || (nj::getIntOr(*value, -1) >= 0 && nj::getIntOr(*value, -1) <= 100)));
    if (resolve && ((!preference && kind != "rating") || !heads || !heads->is_array()
        || heads->empty() || heads->size() > 1024 || !valueValid)) {
        return makeError("Choose a valid resolution and the inspected revision heads", "invalid-request");
    }
    std::vector<std::string> expected;
    if (heads && heads->is_array()) {
        for (const auto &head : *heads) {
            if (!head.is_string() || head.get_ref<const std::string &>().empty()) {
                return makeError("Invalid annotation revision head", "invalid-request");
            }
            expected.push_back(head.get<std::string>());
        }
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    if (resolve) {
        const std::string resolvedPref = preference ? (value ? nj::getStringOr(*value, "clear") : "clear") : std::string{};
        m_core.m_ratingSyncService->editPersonalAnnotation(recording,
            resolvedPref, value ? nj::getIntOr(*value, -1) : -1, std::move(expected),
            [this, send, recording, preference, resolvedPref](std::string id, std::string error) {
                if (!*send) return;
                if (!error.empty()) return (*send)(makeError(error, "annotation-error"));
                if (preference && m_core.m_player != nullptr) {
                    m_core.m_player->updateTrackPreference({}, resolvedPref, recording);
                }
                publishDomainEvent("library", {"annotations"});
                (*send)(Json{{"recording", recording}, {"edit", id}});
            });
        return Json::object();
    }
    auto out = std::make_shared<Json>(Json::object());
    auto ratingHeads = std::make_shared<std::vector<std::string>>();
    const auto read = m_core.m_catalogueOwner->readPair(m_alive.token(),
        [recording, path, out, clearRating, ratingHeads](const PairedRead &snapshot, const auto &) -> CoreResult<void> {
            const auto install = snapshot.core.installation();
            if (!install) return std::unexpected(install.error());
            std::string subject = recording;
            if (subject.empty()) {
                const auto selected = snapshot.core.ratingSelection(path);
                if (!selected) return std::unexpected(selected.error());
                if (!*selected) return std::unexpected(CoreError{CoreErrorCode::Rejected, "No accepted recording for this path"});
                subject = (*selected)->recording;
            }
            const auto views = snapshot.core.personalViews(install->listener, std::span(&subject, 1));
            if (!views) return std::unexpected(views.error());
            if (views->empty()) return {};
            if (clearRating) {
                const auto &ratings = views->front().ratings;
                if (ratings.conflict()) {
                    return std::unexpected(CoreError{CoreErrorCode::StaleRevision, "Inspect and resolve the rating conflict first"});
                }
                for (const auto &head : ratings.heads) ratingHeads->push_back(head.id);
            }
            const auto expose = [](const AnnotationView &view) {
                Json revisionHeads = Json::array();
                Json values = Json::array();
                for (const auto &head : view.heads) {
                    revisionHeads.push_back(head.id);
                    Json annotationValue = nullptr;
                    if (head.value) {
                        if (const auto *number = std::get_if<std::uint64_t>(&head.value->data)) annotationValue = static_cast<std::int64_t>(*number);
                        else if (const auto *text = std::get_if<std::string>(&head.value->data)) annotationValue = *text;
                    }
                    const char *state = head.state == PersonalState::Set ? "set"
                        : head.state == PersonalState::Cleared ? "cleared"
                        : head.state == PersonalState::Erased ? "erased"
                        : head.state == PersonalState::Withheld ? "withheld"
                        : "unknown";
                    values.push_back(Json{
                        {"id", head.id},
                        {"state", state},
                        {"origin", head.origin},
                        {"value", std::move(annotationValue)},
                    });
                }
                return Json{
                    {"heads", std::move(revisionHeads)},
                    {"values", std::move(values)},
                    {"conflict", view.conflict()},
                };
            };
            *out = Json{
                {"recording", subject},
                {"rating", expose(views->front().ratings)},
                {"preference", expose(views->front().preference.group)},
            };
            return {};
        }, [this, send, out, clearRating, ratingHeads](CoreResult<PairedCut> result) {
            if (!*send) return;
            if (!result) return (*send)(makeError(result.error().detail, "annotation-error"));
            if (!clearRating) return (*send)(*out);
            const auto subject = nj::getString(*out, "recording");
            m_core.m_ratingSyncService->editPersonalAnnotation(subject, {}, -1, std::move(*ratingHeads),
                [this, send, subject](std::string id, std::string error) {
                    if (!*send) return;
                    if (!error.empty()) return (*send)(makeError(error, "annotation-error"));
                    publishDomainEvent("library", {"annotations"});
                    (*send)(Json{{"recording", subject}, {"edit", id}});
                });
        });
    if (!read && *send) (*send)(makeError(read.error().detail, "annotation-error"));
    return Json::object();
}

Json RuntimeIpcV2::handleDuplicateCopies(const Json &args, bool edit)
{
    using namespace muzaiten::domain;
    const auto group = nj::getInt64(args, "group_id", -1);
    const Json *pathVal = nj::findField(args, "path");
    if (edit && (group < 0 || (pathVal && !pathVal->is_string()))) {
        return makeError("Choose a duplicate group and copy", "invalid-request");
    }
    const std::string pathStr = pathVal ? nj::getStringOr(*pathVal) : std::string{};
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    if (edit && m_core.m_selectedHistory) {
        m_core.editContentGroupPin(group, pathStr, m_alive.token(), [this, send](CoreResult<void> result) {
            if (!*send) return;
            if (result) {
                publishDomainEvent("library", {"duplicate_copies"});
                (*send)(Json{{"updated", true}});
            } else {
                (*send)(makeError(result.error().detail, "duplicate-pin-error"));
            }
        });
        return Json::object();
    }
    if (edit) {
        if (!m_core.m_database) {
            (*send)(makeError("The library is unavailable"));
            return Json::object();
        }
        FeatureStore features(m_core.featuresPath());
        const std::string pathStd = pathStr;
        const auto groupPaths = features.pathsInGroup(group);
        if (!features.isOpen() || groupPaths.size() < 2
            || (!pathStd.empty() && !std::ranges::contains(groupPaths, pathStd))) {
            (*send)(makeError("The selected duplicate group or copy is unavailable", "not-found"));
            return Json::object();
        }
        const bool ok = pathStd.empty() ? m_core.m_database->removeContentGroupPin(group)
            : m_core.m_database->setContentGroupPin(group, pathStd);
        if (ok) publishDomainEvent("library", {"duplicate_copies"});
        (*send)(ok ? Json{{"updated", true}} : makeError(m_core.m_database->lastError()));
        return Json::object();
    }
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(ctx->token(), 1, [](LibraryReader::Stores &stores) {
        if (!stores.selectedCatalogue) return AudioAnalysisData::loadDuplicateGroups(stores.library, stores.features);
        const auto core = CoreStore::open(*stores.selectedCatalogue);
        if (!core) throw std::runtime_error(core.error().detail);
        auto groups = AudioAnalysisData::loadDuplicateGroups(*core, stores.library, stores.features);
        if (!groups) throw std::runtime_error(groups.error().detail);
        return std::move(*groups);
    }, [ctx, send](Async::Result<std::vector<AudioAnalysisData::DuplicateGroup>> result) {
        if (!*send) return;
        if (!result.ok() || !result.value) {
            return (*send)(makeError(result.error.message, "duplicate-list-error"));
        }
        Json list = Json::array();
        for (const auto &duplicate : *result.value) {
            Json copies = Json::array();
            for (const auto &copy : duplicate.copies) {
                copies.push_back(Json{
                    {"path", copy.path},
                    {"title", copy.title},
                    {"artist", copy.artist},
                    {"album", copy.album},
                    {"codec", copy.codec},
                    {"bit_depth", copy.bitDepth},
                    {"sample_rate_hz", copy.sampleRateHz},
                    {"bitrate_kbps", copy.bitrateKbps},
                    {"size_bytes", static_cast<std::int64_t>(pathFileSize(copy.path))},
                    {"quality", copy.qualitySummary},
                    {"pinned", copy.pinned},
                    {"best", copy.best},
                });
            }
            list.push_back(Json{{"id", static_cast<std::int64_t>(duplicate.groupId)}, {"copies", std::move(copies)}});
        }
        (*send)(Json{{"groups", std::move(list)}});
    });
    return Json::object();
}

Json RuntimeIpcV2::handleRadioProfileEdit(const Json &args)
{
    const std::string action = nj::getString(args, "action");
    const std::string name = muzaiten::native::trimUnicode(nj::getString(args, "name"));
    const std::string expected = nj::getString(args, "expected_profile");
    const RadioProfile before = m_core.activeRadioProfile();
    if (!expected.empty() && expected != before.name) {
        return makeError("The active radio profile changed", "stale-precondition");
    }

    bool ok = false;
    if (action == "create" || action == "duplicate" || action == "rename") {
        if (name.empty() || name.size() > RadioProfileExchange::MaximumNameLength) {
            return makeError("Enter a profile name from 1 to 200 characters", "invalid-request");
        }
        ok = action == "rename" ? m_core.renameActiveRadioProfile(name)
            : m_core.createRadioProfile(name, action == "duplicate");
    } else if (action == "delete") {
        ok = m_core.deleteActiveRadioProfile();
    } else if (action == "reset") {
        ok = m_core.resetActiveRadioProfile();
    } else if (action == "settings") {
        RadioProfile draft = before;
        const Json *weights = nj::findField(args, "weights");
        const Json *decay = nj::findField(args, "session_decay");
        if ((weights && !weights->is_object()) || (decay && !decay->is_object())) {
            return makeError("Weights and session decay must be JSON objects", "invalid-request");
        }
        if (weights) {
            for (auto it = weights->begin(); it != weights->end(); ++it) {
                const std::string &k = it.key();
                const auto specs = TrackScorer::weightSpecs();
                const auto spec = std::ranges::find(specs, k, &TrackScorer::WeightSpec::key);
                if (spec == specs.end() || !it.value().is_number()
                    || it.value().get<double>() < spec->minimum || it.value().get<double>() > spec->maximum) {
                    return makeError(std::format("Invalid radio weight: {}", k),
                                     "invalid-request");
                }
                TrackScorer::setWeightValue(draft.weights, k, it.value().get<double>());
            }
        }
        if (decay) {
            for (auto it = decay->begin(); it != decay->end(); ++it) {
                const std::string k = it.key();
                const Json &value = it.value();
                if (k == "start_after" && nj::getIntOr(value, -1) >= 1 && nj::getIntOr(value, -1) <= 1000) {
                    draft.sessionDecay.decayStartTrack = nj::getIntOr(value);
                } else if (k == "curve" && value.is_string()
                           && (nj::getStringOr(value) == "linear"
                               || nj::getStringOr(value) == "exponential")) {
                    draft.sessionDecay.decayCurve = nj::getStringOr(value) == "exponential" ? 1.0 : 0.0;
                } else if (value.is_number() && value.get<double>() >= 0 && value.get<double>() <= 1
                           && k == "novelty_floor") {
                    draft.sessionDecay.noveltyDecayFloor = value.get<double>();
                } else if (value.is_number() && value.get<double>() >= 0 && value.get<double>() <= 1
                           && k == "rating_floor") {
                    draft.sessionDecay.ratingDecayFloor = value.get<double>();
                } else {
                    return makeError(std::format("Invalid session decay setting: {}", k), "invalid-request");
                }
            }
        }
        if (draft == before) return handleRadioProfilesList();
        draft.origin = RadioProfile::Origin::Manual;
        ok = m_core.previewActiveRadioProfile(draft) && m_core.commitActiveRadioProfilePreview();
        if (!ok) m_core.restoreActiveRadioProfile(before);
    } else {
        return makeError("Unknown radio profile action", "invalid-request");
    }

    if (!ok) return makeError("The radio profile change could not be saved", "profile-error");
    publishDomainEvent("radio", {"profile"});
    return handleRadioProfilesList();
}

Json RuntimeIpcV2::handleRadioProfileExchange(const Json &args)
{
    const auto path = muzaiten::native::trimUnicode(nj::getString(args, "path"));
    const auto action = nj::getString(args, "action");
    if (path.empty() || !path.starts_with('/')) {
        return makeError("Choose an absolute path for the radio profile", "invalid-request");
    }
    std::string ioError;
    if (action == "export") {
        if (!RadioProfileExchange::write(path, m_core.activeRadioProfile(),
                nj::getBool(args, "allow_learned"),
                nj::getBool(args, "replace"), &ioError)) {
            return makeError(ioError, "profile-export-failed");
        }
        return Json{{"exported", true}};
    }
    if (action != "import") {
        return makeError("Choose import or export", "invalid-request");
    }
    RadioProfile profile;
    std::string error;
    if (!RadioProfileExchange::read(path, &profile, &ioError)) {
        return makeError(ioError, "profile-import-failed");
    }
    if (!m_core.importRadioProfile(profile, nj::getBool(args, "replace"), &error)) {
        return makeError(error, "profile-import-failed");
    }
    publishDomainEvent("radio", {"profile"});
    return handleRadioProfilesList();
}

Json RuntimeIpcV2::handleRadioProfilesList()
{
    const std::string activeName = m_core.activeRadioProfile().name;
    const int exploration = m_core.radioExploration();
    const int batchSize = m_core.radioBatchSize();
    const int refillThreshold = m_core.radioRefillThreshold();
    const std::string anchorMode = m_core.radioAnchorMode();
    const auto specs = TrackScorer::weightSpecs();

    Json weightSpecs = Json::array();
    for (const auto &spec : specs) {
        weightSpecs.push_back(Json{
            {"key", spec.key},
            {"label", spec.label},
            {"minimum", spec.minimum},
            {"maximum", spec.maximum},
        });
    }
    Json profilesArr = Json::array();
    for (const RadioProfile &p : m_core.radioProfiles()) {
        Json weightsObj = Json::object();
        for (const TrackScorer::WeightSpec &spec : specs) {
            double val = spec.defaultValue;
            TrackScorer::weightValue(p.weights, spec.key, &val);
            weightsObj[spec.key] = val;
        }
        profilesArr.push_back(Json{
            {"name", p.name},
            {"active", p.name == activeName},
            {"exploration", exploration},
            {"batch_size", batchSize},
            {"refill_threshold", refillThreshold},
            {"anchor_mode", anchorMode},
            {"created_at", p.createdAtUtc},
            {"modified_at", p.modifiedAtUtc},
            {"weights", std::move(weightsObj)},
            {"session_decay", Json{
                {"start_after", p.sessionDecay.decayStartTrack},
                {"curve", p.sessionDecay.decayCurve >= 0.5 ? "exponential" : "linear"},
                {"novelty_floor", p.sessionDecay.noveltyDecayFloor},
                {"rating_floor", p.sessionDecay.ratingDecayFloor},
            }},
        });
    }

    return Json{
        {"active_profile", activeName},
        {"exploration", exploration},
        {"batch_size", batchSize},
        {"refill_threshold", refillThreshold},
        {"anchor_mode", anchorMode},
        {"adventurous", m_core.radioAdventurous()},
        {"can_undo", m_core.canUndoRadioProfile()},
        {"can_redo", m_core.canRedoRadioProfile()},
        {"profiles", std::move(profilesArr)},
        {"weight_specs", std::move(weightSpecs)},
    };
}

Json RuntimeIpcV2::handleRadioProfileSelect(const Json &args)
{
    const std::string name = muzaiten::native::trimUnicode(nj::getString(args, "name"));
    if (name.empty()) {
        return makeError("radio-profile-select requires \"name\"", "invalid-request");
    }
    if (!m_core.selectRadioProfile(name)) {
        return makeError("Radio profile not found", "not-found");
    }
    publishDomainEvent("radio", {"profile"});
    return Json{
        {"active_profile", m_core.activeRadioProfile().name},
        {"can_undo", m_core.canUndoRadioProfile()},
        {"can_redo", m_core.canRedoRadioProfile()},
        {"status", radioStatusJson()},
    };
}

Json RuntimeIpcV2::handleRadioProfileUndo()
{
    const bool applied = m_core.undoRadioProfile();
    if (applied) {
        publishDomainEvent("radio", {"profile", "weights"});
    }
    Json out = rankingConfigJson();
    out["applied"] = applied;
    return out;
}

Json RuntimeIpcV2::handleRadioProfileRedo()
{
    const bool applied = m_core.redoRadioProfile();
    if (applied) {
        publishDomainEvent("radio", {"profile", "weights"});
    }
    Json out = rankingConfigJson();
    out["applied"] = applied;
    return out;
}

Json RuntimeIpcV2::collectExclusionsJson() const
{
    Json out = Json::array();
    if (m_core.m_database == nullptr) return out;

    const auto neverRadioSet = m_core.m_database->flaggedPaths(Database::TrackFlag::NeverRadio);
    std::vector<std::string> neverRadio(neverRadioSet.begin(), neverRadioSet.end());
    std::sort(neverRadio.begin(), neverRadio.end());
    for (const std::string &path : neverRadio) {
        out.push_back(Json{
            {"kind", "track"},
            {"value", TrackJson::publicPath(path)},
        });
    }

    const auto ignoredGenresSet = m_core.m_database->ignoredRadioGenres();
    std::vector<std::string> ignoredGenres(ignoredGenresSet.begin(), ignoredGenresSet.end());
    std::sort(ignoredGenres.begin(), ignoredGenres.end());
    for (const std::string &genre : ignoredGenres) {
        out.push_back(Json{
            {"kind", "genre"},
            {"value", genre},
        });
    }

    const Search::RankConfig rankCfg = Search::RankConfig::fromJsonString(
        m_core.m_database->setting("search.ranking"));
    for (const Search::ExcludeRule &rule : rankCfg.excludes) {
        out.push_back(Json{
            {"kind", rule.scope == Search::ExcludeScope::Path ? "path" : "any"},
            {"value", rule.glob},
        });
    }

    const Json custom = nj::parseJsonArray(
        m_core.m_database->setting("taste.exclusions")).value_or(Json::array());
    for (const Json &v : custom) {
        const std::string kind = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(v, "kind")));
        const std::string value = muzaiten::native::trimUnicode(nj::getString(v, "value"));
        if (!kind.empty() && !value.empty()) {
            out.push_back(Json{
                {"kind", kind},
                {"value", value},
            });
        }
    }
    return out;
}

namespace {

// Exclusions that a Core library keeps outside the older database.
struct CoreExclusions {
    std::vector<std::string> tracks;
    std::vector<std::string> genres;
};

void appendCoreExclusions(Json &exclusions, CoreExclusions core)
{
    std::set<std::pair<std::string, std::string>> listed;
    for (const Json &v : exclusions) {
        listed.emplace(nj::getString(v, "kind"), nj::getString(v, "value"));
    }
    const auto append = [&](const std::string &kind, std::vector<std::string> values) {
        std::sort(values.begin(), values.end());
        for (std::string &value : values) {
            if (listed.emplace(kind, value).second) {
                exclusions.push_back(Json{{"kind", kind}, {"value", std::move(value)}});
            }
        }
    };
    for (std::string &path : core.tracks) path = TrackJson::publicPath(path);
    append("track", std::move(core.tracks));
    append("genre", std::move(core.genres));
}

CoreExclusions readCoreExclusions(LibraryReader::Stores &stores)
{
    CoreExclusions out;
    if (stores.selectedCatalogue == nullptr) return out;
    const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
    if (!core) return out;
    if (const auto settings = core->genreSettings()) {
        out.genres.assign(settings->ignored.begin(), settings->ignored.end());
    }
    if (const auto files = SelectedRadioLibrary::read(*core, stores.library)) {
        for (const auto &[filePath, file] : *files) {
            if (file.canonicalNeverRadio || file.neverRadio) out.tracks.push_back(file.track.path);
        }
    }
    return out;
}

} // namespace

Json RuntimeIpcV2::handleTasteProfileStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    struct ArtistAgg {
        std::string name;
        double score = 0.0;
        int plays = 0;
    };
    struct GenreAgg {
        std::string name;
        double score = 0.0;
        int plays = 0;
    };
    struct TrackAgg {
        std::string title;
        std::string artist;
        std::string album;
        std::string path;
        double score = 0.0;
        int plays = 0;
    };
    struct TasteSnapshot {
        int totalListens = 0;
        std::vector<ArtistAgg> topArtists;
        std::vector<GenreAgg> topGenres;
        std::vector<TrackAgg> topTracks;
        CoreExclusions coreExclusions;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [](LibraryReader::Stores &stores) -> TasteSnapshot {
            TasteSnapshot snap;
            snap.totalListens = stores.totalListens();

            std::unordered_map<std::string, Track> trackByPath;
            std::unordered_map<std::string, std::vector<std::string>> genresByPath;
            std::unordered_map<std::string, std::string> genreAliases;

            if (stores.selectedCatalogue != nullptr) {
                const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
                if (core) {
                    if (const auto gs = core->genreSettings()) {
                        genreAliases = gs->aliases;
                        for (const auto &ig : gs->ignored) {
                            snap.coreExclusions.genres.push_back(ig);
                        }
                    }
                    if (const auto files = SelectedRadioLibrary::read(*core, stores.library)) {
                        for (const auto &[filePath, file] : *files) {
                            if (file.canonicalNeverRadio || file.neverRadio) {
                                snap.coreExclusions.tracks.push_back(file.track.path);
                            }
                            trackByPath.insert_or_assign(file.track.path, file.track);
                            genresByPath.insert_or_assign(file.track.path, file.foldedGenres);
                        }
                    }
                }
            } else {
                genreAliases = stores.library.genreAliases();
                const std::vector<Track> all = stores.library.allTracks();
                trackByPath.reserve(all.size());
                for (const Track &t : all) {
                    trackByPath.insert_or_assign(t.path, t);
                    std::vector<std::string> genres = stores.library.genresForTrack(t.path);
                    if (!genres.empty()) {
                        genresByPath.insert_or_assign(t.path, std::move(genres));
                    }
                }
            }

            const std::unordered_map<std::string, ListenHistoryStore::TrackAffinityRow> affinities = stores.history.trackAffinities();
            const std::vector<ListenHistoryStore::HistoryRow> listens = stores.historyRows(kMaxCollectionLimit, 0);

            std::unordered_map<std::string, int> listenCountsByPath;
            std::unordered_map<std::string, Track> fallbackTrackByPath;
            for (const ListenHistoryStore::HistoryRow &row : listens) {
                const std::string key = !row.track.path.empty()
                    ? row.track.path
                    : (row.track.artistName + '\x1f' + row.track.title);
                ++listenCountsByPath[key];
                fallbackTrackByPath.try_emplace(key, row.track);
            }

            std::unordered_set<std::string> allKeys;
            for (const auto &[k, v] : affinities) allKeys.insert(k);
            for (const auto &[k, v] : listenCountsByPath) allKeys.insert(k);

            std::unordered_map<std::string, ArtistAgg> artistMap;
            std::unordered_map<std::string, GenreAgg> genreMap;

            for (const std::string &key : allKeys) {
                const auto affIt = affinities.find(key);
                const ListenHistoryStore::TrackAffinityRow aff = affIt != affinities.end()
                    ? affIt->second : ListenHistoryStore::TrackAffinityRow{};
                const auto lcIt = listenCountsByPath.find(key);
                const int listenCount = lcIt != listenCountsByPath.end() ? lcIt->second : 0;
                const int plays = std::max({aff.listenCount, aff.baselineMax, listenCount});
                if (plays <= 0 && aff.playEvents <= 0) continue;

                Track t;
                if (const auto tIt = trackByPath.find(key); tIt != trackByPath.end()) {
                    t = tIt->second;
                } else if (const auto fbIt = fallbackTrackByPath.find(key); fbIt != fallbackTrackByPath.end()) {
                    t = fbIt->second;
                }
                const std::string title = !t.title.empty()
                    ? t.title
                    : (!t.filename.empty() ? t.filename : completeBaseName(key));
                const std::string artist = !t.artistName.empty() ? t.artistName : t.albumArtistName;

                double score = static_cast<double>(plays)
                    + static_cast<double>(aff.finished) * 0.5
                    - static_cast<double>(aff.skipped) * 0.25;
                if (t.effectiveRating0To100 >= 0) {
                    score += (static_cast<double>(t.effectiveRating0To100) / 100.0) * 1.5;
                }
                if (score < 0.0) score = 0.0;

                snap.topTracks.push_back(TrackAgg{
                    title, artist, t.albumTitle,
                    TrackJson::publicPath(t.path.empty() ? key : t.path), score, plays});

                if (!artist.empty()) {
                    const std::string foldedArtist = muzaiten::native::caseFold(artist);
                    auto &agg = artistMap[foldedArtist];
                    if (agg.name.empty()) agg.name = artist;
                    agg.score += score;
                    agg.plays += plays;
                }

                if (const auto gIt = genresByPath.find(key); gIt != genresByPath.end()) {
                    std::unordered_set<std::string> seenCanon;
                    for (const std::string &g : gIt->second) {
                        const std::string canonStd = GenreTags::canonical(GenreTags::folded(g), genreAliases);
                        if (canonStd.empty() || GenreTags::isNonGenre(canonStd)) continue;
                        const std::string canon = canonStd;
                        if (seenCanon.contains(canon)) continue;
                        seenCanon.insert(canon);
                        auto &gAgg = genreMap[canon];
                        if (gAgg.name.empty()) gAgg.name = canon;
                        gAgg.score += score;
                        gAgg.plays += plays;
                    }
                }
            }

            // Fallback to library genre counts when no listening history exists yet.
            if (genreMap.empty()) {
                for (const auto &[pathKey, genres] : genresByPath) {
                    std::unordered_set<std::string> seenCanon;
                    for (const std::string &g : genres) {
                        const std::string canonStd = GenreTags::canonical(GenreTags::folded(g), genreAliases);
                        if (canonStd.empty() || GenreTags::isNonGenre(canonStd)) continue;
                        const std::string canon = canonStd;
                        if (seenCanon.contains(canon)) continue;
                        seenCanon.insert(canon);
                        auto &gAgg = genreMap[canon];
                        if (gAgg.name.empty()) gAgg.name = canon;
                        gAgg.score += 1.0;
                    }
                }
            }

            snap.topArtists.reserve(artistMap.size());
            for (auto it = artistMap.cbegin(); it != artistMap.cend(); ++it) {
                snap.topArtists.push_back(it->second);
            }
            snap.topGenres.reserve(genreMap.size());
            for (auto it = genreMap.cbegin(); it != genreMap.cend(); ++it) {
                snap.topGenres.push_back(it->second);
            }

            std::sort(snap.topArtists.begin(), snap.topArtists.end(), [](const ArtistAgg &a, const ArtistAgg &b) {
                if (a.score != b.score) return a.score > b.score;
                if (a.plays != b.plays) return a.plays > b.plays;
                return muzaiten::native::caseFold(a.name) < muzaiten::native::caseFold(b.name);
            });
            std::sort(snap.topGenres.begin(), snap.topGenres.end(), [](const GenreAgg &a, const GenreAgg &b) {
                if (a.score != b.score) return a.score > b.score;
                if (a.plays != b.plays) return a.plays > b.plays;
                return muzaiten::native::caseFold(a.name) < muzaiten::native::caseFold(b.name);
            });
            std::sort(snap.topTracks.begin(), snap.topTracks.end(), [](const TrackAgg &a, const TrackAgg &b) {
                if (a.score != b.score) return a.score > b.score;
                if (a.plays != b.plays) return a.plays > b.plays;
                return muzaiten::native::caseFold(a.title) < muzaiten::native::caseFold(b.title);
            });
            return snap;
        },
        [this, ctx, sharedReply](Async::Result<TasteSnapshot> res) mutable {
            if (!*sharedReply) return;
            if (!res.ok() || !res.value) {
                (*sharedReply)(makeError(res.error.message.empty() ? "Taste profile read failed"
                                                                   : res.error.message));
                return;
            }
            const TasteSnapshot &snap = *res.value;
            Json artistsArr = Json::array();
            for (const ArtistAgg &a : snap.topArtists) {
                artistsArr.push_back(Json{
                    {"name", a.name},
                    {"score", std::round(a.score * 100.0) / 100.0},
                    {"plays", a.plays},
                });
            }
            Json genresArr = Json::array();
            for (const GenreAgg &g : snap.topGenres) {
                genresArr.push_back(Json{
                    {"name", g.name},
                    {"score", std::round(g.score * 100.0) / 100.0},
                    {"plays", g.plays},
                });
            }
            Json tracksArr = Json::array();
            for (const TrackAgg &t : snap.topTracks) {
                tracksArr.push_back(Json{
                    {"title", t.title},
                    {"artist", t.artist},
                    {"album", t.album},
                    {"path", t.path},
                    {"score", std::round(t.score * 100.0) / 100.0},
                    {"plays", t.plays},
                });
            }

            Json exclusions = collectExclusionsJson();
            appendCoreExclusions(exclusions, std::move(snap.coreExclusions));

            Json tasteSeeds = Json::array();
            std::map<std::string, TasteProfile> seeds;
            std::string seedErr;
            if (TasteProfiles::load(&seeds, &seedErr)) {
                for (const auto &[k, v] : seeds) {
                    tasteSeeds.push_back(k);
                }
            }

            (*sharedReply)(Json{
                {"total_listens", snap.totalListens},
                {"top_artists", std::move(artistsArr)},
                {"top_genres", std::move(genresArr)},
                {"top_tracks", std::move(tracksArr)},
                {"exclusions", std::move(exclusions)},
                {"taste_seeds", std::move(tasteSeeds)},
                {"active_taste_seed", m_core.activeTasteSeedName()},
            });
        });
    return Json::object();
}

Json RuntimeIpcV2::handleTasteProfileExclude(const Json &args)
{
    const std::string kind = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "kind")));
    const std::string value = muzaiten::native::trimUnicode(nj::getString(args, "value"));
    const bool remove = nj::getBool(args, "remove", false);
    if (kind.empty() || value.empty()) {
        return makeError("taste-profile-exclude requires \"kind\" and \"value\"",
                         "invalid-request");
    }
    if (m_core.m_database == nullptr) {
        return makeError("Library database is unavailable");
    }

    // On Core the full list needs a read of the library, which runs on the
    // library reader. The desktop replaces its list with the one in the reply.
    const auto sendExclusions = [this](Json payload, std::shared_ptr<IpcServer::Reply> sharedReply) {
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->read(ctx->token(), 1, readCoreExclusions,
            [this, ctx, payload = std::move(payload), sharedReply = std::move(sharedReply)](
                Async::Result<CoreExclusions> result) mutable {
                if (!*sharedReply) return;
                Json exclusions = collectExclusionsJson();
                if (result.ok() && result.value) appendCoreExclusions(exclusions, std::move(*result.value));
                payload["exclusions"] = std::move(exclusions);
                (*sharedReply)(std::move(payload));
            });
    };
    const auto replyWithExclusions = [this, &sendExclusions](Json payload) {
        if (!m_core.m_selectedHistory) {
            payload["exclusions"] = collectExclusionsJson();
            return payload;
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError("Deferred IPC reply is unavailable");
        }
        sendExclusions(std::move(payload), std::make_shared<IpcServer::Reply>(std::move(reply)));
        return Json::object();
    };

    if (kind == "track") {
        if (m_core.m_selectedHistory) {
            auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
            if (!reply) {
                if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
                return makeError("Deferred IPC reply is unavailable");
            }
            auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
            const auto alive = m_alive.token();
            m_core.setTrackFlagForSongAsync(
                value, "never_radio", !remove,
                [this, alive, kind, value, remove, sharedReply, sendExclusions](bool ok, const std::vector<std::string> &) mutable {
                    if (!alive.alive() || !*sharedReply) return;
                    if (!ok) {
                        (*sharedReply)(makeError("Failed to update track exclusion"));
                        return;
                    }
                    publishDomainEvent("radio", {"exclusions"});
                    sendExclusions(Json{
                        {"kind", kind},
                        {"value", value},
                        {"removed", remove},
                    }, sharedReply);
                });
            return Json::object();
        }
        if (!m_core.setTrackFlagForSong(value, "never_radio", !remove)) {
            return makeError("Track not found or could not update track exclusion",
                             "not-found");
        }
        publishDomainEvent("radio", {"exclusions"});
        return Json{
            {"kind", kind},
            {"value", value},
            {"removed", remove},
            {"exclusions", collectExclusionsJson()},
        };
    }

    if (kind == "genre") {
        const std::string foldedStd = GenreTags::folded(value);
        if (foldedStd.empty()) {
            return makeError("Genre name cannot be empty", "invalid-request");
        }
        const std::string folded = foldedStd;
        const muzaiten::domain::EditIgnoredRadioGenre edit{foldedStd, !remove, !remove};
        if (m_core.m_selectedHistory) {
            auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
            if (!reply) {
                if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
                return makeError("Deferred IPC reply is unavailable");
            }
            auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
            m_core.editGenreSettings(
                edit, m_alive.token(),
                [this, kind, remove, sharedReply, sendExclusions](muzaiten::domain::CoreResult<std::string> res) mutable {
                    if (!*sharedReply) return;
                    if (!res) {
                        (*sharedReply)(makeError(res.error().detail));
                        return;
                    }
                    publishDomainEvent("radio", {"exclusions"});
                    publishDomainEvent("library", {"genres"});
                    sendExclusions(Json{
                        {"kind", kind},
                        {"value", *res},
                        {"removed", remove},
                    }, sharedReply);
                });
            return Json::object();
        }
        std::string errStd;
        const std::string canonical = GenreCuration::editLegacySettings(*m_core.m_database, edit, errStd);
        if (!errStd.empty()) {
            return makeError(errStd);
        }
        publishDomainEvent("radio", {"exclusions"});
        publishDomainEvent("library", {"genres"});
        return Json{
            {"kind", kind},
            {"value", canonical},
            {"removed", remove},
            {"exclusions", collectExclusionsJson()},
        };
    }

    if (kind == "path" || kind == "any") {
        Search::RankConfig cfg = Search::RankConfig::fromJsonString(
            m_core.m_database->setting("search.ranking"));
        const Search::ExcludeScope scope = kind == "path"
            ? Search::ExcludeScope::Path
            : Search::ExcludeScope::AnyField;
        const std::string valueStd = value;
        if (remove) {
            std::erase_if(cfg.excludes, [&](const Search::ExcludeRule &r) {
                return r.scope == scope && r.glob == valueStd;
            });
        } else {
            const bool exists = std::ranges::any_of(cfg.excludes, [&](const Search::ExcludeRule &r) {
                return r.scope == scope && r.glob == valueStd;
            });
            if (!exists) {
                cfg.excludes.push_back(Search::ExcludeRule{valueStd, scope});
            }
        }
        if (!m_core.m_database->setSetting("search.ranking", cfg.toJsonString())) {
            return makeError(m_core.m_database->lastError());
        }
        refreshSearchRanking();
        publishDomainEvent("search", {"ranking"});
        publishDomainEvent("radio", {"exclusions"});
        return replyWithExclusions(Json{
            {"kind", kind},
            {"value", value},
            {"removed", remove},
        });
    }

    if (kind == "artist" || kind == "pattern" || kind == "album") {
        Json current = nj::parseJsonArray(
            m_core.m_database->setting("taste.exclusions")).value_or(Json::array());
        Json next = Json::array();
        bool exists = false;
        for (const Json &v : current) {
            const std::string k = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(v, "kind")));
            const std::string val = muzaiten::native::trimUnicode(nj::getString(v, "value"));
            if (k.empty() || val.empty()) continue;
            if (k == kind && muzaiten::native::caseFold(val) == muzaiten::native::caseFold(value)) {
                exists = true;
                if (remove) continue;
            }
            next.push_back(Json{{"kind", k}, {"value", val}});
        }
        if (!remove && !exists) {
            next.push_back(Json{{"kind", kind}, {"value", value}});
        }
        if (!m_core.m_database->setSetting(
                "taste.exclusions",
                nj::dumpJson(next))) {
            return makeError(m_core.m_database->lastError());
        }
        publishDomainEvent("radio", {"exclusions"});
        return replyWithExclusions(Json{
            {"kind", kind},
            {"value", value},
            {"removed", remove},
        });
    }

    return makeError("taste-profile-exclude \"kind\" must be track, genre, artist, album, path, any, or pattern",
                     "invalid-request");
}

Json RuntimeIpcV2::rankingConfigJson() const
{
    const RadioProfile &profile = m_core.activeRadioProfile();
    const auto specs = TrackScorer::weightSpecs();
    Json weightsArr = Json::array();
    for (const TrackScorer::WeightSpec &spec : specs) {
        double currentVal = spec.defaultValue;
        TrackScorer::weightValue(profile.weights, spec.key, &currentVal);
        weightsArr.push_back(Json{
            {"key", spec.key},
            {"label", spec.label},
            {"tooltip", spec.tooltip},
            {"value", currentVal},
            {"min", spec.minimum},
            {"max", spec.maximum},
            {"default_value", spec.defaultValue},
            {"fallback_only", spec.fallbackOnly},
        });
    }

    const Search::RankConfig searchCfg = m_core.m_database != nullptr
        ? Search::RankConfig::fromJsonString(m_core.m_database->setting("search.ranking"))
        : Search::RankConfig::defaultConfig();
    const Json searchJson = searchCfg.toJson();

    return Json{
        {"active_profile", profile.name},
        {"can_undo", m_core.canUndoRadioProfile()},
        {"can_redo", m_core.canRedoRadioProfile()},
        {"weights", std::move(weightsArr)},
        {"rules", nj::getArrayOrEmpty(searchJson, "rules")},
        {"excludes", nj::getArrayOrEmpty(searchJson, "excludes")},
    };
}

Json RuntimeIpcV2::handleRankingConfigGet()
{
    return rankingConfigJson();
}

Json RuntimeIpcV2::handleRankingConfigSet(const Json &args)
{
    const bool reset = nj::getBool(args, "reset", false);
    if (reset) {
        m_core.resetActiveRadioProfile();
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting("search.ranking",
                                          Search::RankConfig::defaultConfig().toJsonString());
        }
    }

    if (const Json *rawWeights = nj::findField(args, "weights")) {
        RadioProfile updated = m_core.activeRadioProfile();
        const auto specs = TrackScorer::weightSpecs();
        std::unordered_map<std::string, TrackScorer::WeightSpec> specByKey;
        for (const auto &s : specs) specByKey.emplace(s.key, s);

        auto applyEntry = [&](const std::string &key, const Json &val) -> std::string {
            const std::string keyStd = key;
            const auto it = specByKey.find(keyStd);
            if (it == specByKey.end()) {
                return std::format("Unknown ranking weight key: {}", key);
            }
            if (!val.is_number()) {
                return std::format("Ranking weight \"{}\" must be numeric", key);
            }
            const double num = val.get<double>();
            if (!std::isfinite(num)) {
                return std::format("Ranking weight \"{}\" must be finite", key);
            }
            const double clamped = std::clamp(num, it->second.minimum, it->second.maximum);
            TrackScorer::setWeightValue(updated.weights, keyStd, clamped);
            return {};
        };

        if (rawWeights->is_object()) {
            for (auto it = rawWeights->begin(); it != rawWeights->end(); ++it) {
                const std::string err = applyEntry(it.key(), it.value());
                if (!err.empty()) return makeError(err, "invalid-request");
            }
        } else if (rawWeights->is_array()) {
            for (const Json &item : *rawWeights) {
                const std::string err = applyEntry(nj::getString(item, "key"),
                                               nj::getValue(item, "value"));
                if (!err.empty()) return makeError(err, "invalid-request");
            }
        } else {
            return makeError("ranking-config-set \"weights\" must be an object or array",
                             "invalid-request");
        }

        m_core.previewActiveRadioProfile(updated);
        m_core.commitActiveRadioProfilePreview();
    }

    if (m_core.m_database != nullptr
        && (nj::hasField(args, "rules") || nj::hasField(args, "excludes"))) {
        Search::RankConfig current = Search::RankConfig::fromJsonString(
            m_core.m_database->setting("search.ranking"));
        Json merged = current.toJson();
        if (const Json *rulesVal = nj::findField(args, "rules"); rulesVal && rulesVal->is_array()) {
            merged["rules"] = *rulesVal;
        }
        if (const Json *excludesVal = nj::findField(args, "excludes"); excludesVal && excludesVal->is_array()) {
            merged["excludes"] = *excludesVal;
        }
        const Search::RankConfig parsed = Search::RankConfig::fromJson(merged);
        if (!m_core.m_database->setSetting("search.ranking", parsed.toJsonString())) {
            return makeError(m_core.m_database->lastError());
        }
    }

    if (reset || nj::hasField(args, "rules") || nj::hasField(args, "excludes")) {
        refreshSearchRanking();
        publishDomainEvent("search", {"ranking"});
    }
    if (reset || nj::hasField(args, "weights")) {
        publishDomainEvent("radio", {"weights"});
    }
    return rankingConfigJson();
}

void RuntimeIpcV2::replyWithGenreCurationStatus(IpcServer::Reply reply)
{
    struct GenreSnapshot {
        std::vector<GenreCuration::ReportRow> rows;
        std::unordered_map<std::string, std::string> aliases;
        std::unordered_set<std::string> ignored;
        int taggedTrackTotal = 0;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [](LibraryReader::Stores &stores) -> GenreSnapshot {
            GenreSnapshot snap;
            muzaiten::domain::GenreSettings settings;
            if (stores.selectedCatalogue != nullptr) {
                const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
                if (!core) throw std::runtime_error(core.error().detail);
                auto current = core->genreSettings();
                if (!current) throw std::runtime_error(current.error().detail);
                auto rows = GenreCuration::buildReportRows(*core, stores.library, *current, &snap.taggedTrackTotal);
                if (!rows) throw std::runtime_error(rows.error().detail);
                snap.rows = std::move(*rows);
                settings = std::move(*current);
            } else {
                snap.rows = GenreCuration::buildReportRows(stores.library, &snap.taggedTrackTotal);
                settings = GenreCuration::legacySettings(stores.library);
            }
            for (const auto &[k, v] : settings.aliases) {
                snap.aliases.insert_or_assign(k, v);
            }
            for (const auto &g : settings.ignored) {
                snap.ignored.insert(g);
            }
            return snap;
        },
        [ctx, sharedReply](Async::Result<GenreSnapshot> res) mutable {
            if (!*sharedReply) return;
            if (!res.ok() || !res.value) {
                (*sharedReply)(makeError(res.error.message.empty() ? "Genre curation read failed"
                                                                   : res.error.message));
                return;
            }
            const GenreSnapshot &snap = *res.value;
            Json genresArr = Json::array();
            for (const GenreCuration::ReportRow &row : snap.rows) {
                const std::string qGenre = row.genre;
                const std::string qCanonical = row.canonical;
                const std::string aliasOf = mapValue(snap.aliases, qGenre);
                const bool hidden = snap.ignored.contains(qCanonical) || snap.ignored.contains(qGenre);
                genresArr.push_back(Json{
                    {"name", row.genre},
                    {"track_count", row.df},
                    {"alias_of", aliasOf},
                    {"canonical", row.canonical},
                    {"hidden", hidden},
                    {"status", row.status},
                    {"idf", std::round(row.idf * 1000.0) / 1000.0},
                    {"sample_artists", row.sampleArtists},
                    {"flags", row.flags},
                });
            }

            std::vector<std::string> aliasKeys;
            aliasKeys.reserve(snap.aliases.size());
            for (const auto &[k, _] : snap.aliases) aliasKeys.push_back(k);
            std::sort(aliasKeys.begin(), aliasKeys.end());
            Json aliasesArr = Json::array();
            for (const std::string &from : aliasKeys) {
                aliasesArr.push_back(Json{
                    {"from", from},
                    {"to", mapValue(snap.aliases, from)},
                });
            }

            std::vector<std::string> hiddenList(snap.ignored.begin(), snap.ignored.end());
            std::sort(hiddenList.begin(), hiddenList.end());
            (*sharedReply)(Json{
                {"genres", std::move(genresArr)},
                {"aliases", std::move(aliasesArr)},
                {"hidden", nj::toJsonStringArray(hiddenList)},
                {"tagged_track_total", snap.taggedTrackTotal},
            });
        });
}

Json RuntimeIpcV2::handleGenreCurationStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }
    replyWithGenreCurationStatus(std::move(reply));
    return Json::object();
}

Json RuntimeIpcV2::handleGenreCurationSet(const Json &args)
{
    const std::string action = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "action")));
    const std::string genre = muzaiten::native::trimUnicode(nj::getString(args, "genre"));
    const std::string target = muzaiten::native::trimUnicode(nj::getString(args, "target"));

    if (action != "alias" && action != "unalias"
        && action != "hide" && action != "unhide"
        && action != "reset") {
        return makeError("genre-curation-set \"action\" must be alias, unalias, hide, unhide, or reset",
                         "invalid-request");
    }

    std::vector<muzaiten::domain::GenreSettingsEdit> edits;
    if (action == "alias") {
        const auto valid = GenreCuration::validateAlias(genre, target);
        if (!valid.ok()) {
            return makeError(valid.error, "invalid-request");
        }
        edits.push_back(muzaiten::domain::EditGenreAlias{
            valid.aliasFolded, valid.canonicalFolded, {}});
    } else if (action == "unalias") {
        const std::string folded = GenreTags::folded(genre);
        if (folded.empty()) {
            return makeError("genre-curation-set unalias requires \"genre\"",
                             "invalid-request");
        }
        edits.push_back(muzaiten::domain::EditGenreAlias{folded, std::nullopt, {}});
    } else if (action == "hide" || action == "unhide") {
        const std::string folded = GenreTags::folded(genre);
        if (folded.empty()) {
            return makeError(std::format("genre-curation-set {} requires \"genre\"", action),
                             "invalid-request");
        }
        const bool hide = action == "hide";
        edits.push_back(muzaiten::domain::EditIgnoredRadioGenre{folded, hide, hide});
    } else if (action == "reset") {
        const std::string folded = GenreTags::folded(genre);
        if (!folded.empty()) {
            edits.push_back(muzaiten::domain::EditGenreAlias{folded, std::nullopt, {}});
            edits.push_back(muzaiten::domain::EditIgnoredRadioGenre{folded, false, false});
        }
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError("Deferred IPC reply is unavailable");
    }

    auto runCoreEdits = [this](std::vector<muzaiten::domain::GenreSettingsEdit> pendingEdits, IpcServer::Reply finalReply) mutable {
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(finalReply));
        auto state = std::make_shared<std::pair<std::vector<muzaiten::domain::GenreSettingsEdit>, std::ptrdiff_t>>(
            std::move(pendingEdits), 0);
        auto step = std::make_shared<std::function<void()>>();
        *step = [this, state, sharedReply, step]() mutable {
            if (state->second >= static_cast<std::ptrdiff_t>(state->first.size())) {
                publishDomainEvent("library", {"genres"});
                publishDomainEvent("radio", {"genres"});
                if (*sharedReply) replyWithGenreCurationStatus(std::move(*sharedReply));
                *step = nullptr;
                return;
            }
            const auto edit = state->first.at(state->second++);
            m_core.editGenreSettings(
                edit, m_alive.token(),
                [sharedReply, step](muzaiten::domain::CoreResult<std::string> res) mutable {
                    if (!res) {
                        if (*sharedReply) (*sharedReply)(makeError(res.error().detail));
                        *step = nullptr;
                        return;
                    }
                    (*step)();
                });
        };
        (*step)();
    };

    if (m_core.m_selectedHistory) {
        if (action == "reset" && edits.empty()) {
            auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
            auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
            ensureLibraryReader()->read(
                ctx->token(), 1,
                [](LibraryReader::Stores &stores) -> muzaiten::domain::GenreSettings {
                    if (stores.selectedCatalogue != nullptr) {
                        const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
                        if (!core) throw std::runtime_error(core.error().detail);
                        auto gs = core->genreSettings();
                        if (!gs) throw std::runtime_error(gs.error().detail);
                        return *gs;
                    }
                    return GenreCuration::legacySettings(stores.library);
                },
                [ctx, sharedReply, runCoreEdits = std::move(runCoreEdits)](
                    Async::Result<muzaiten::domain::GenreSettings> res) mutable {
                    if (!*sharedReply) return;
                    if (!res.ok() || !res.value) {
                        (*sharedReply)(makeError(res.error.message.empty()
                                                     ? "Failed to read genre settings"
                                                     : res.error.message));
                        return;
                    }
                    std::vector<muzaiten::domain::GenreSettingsEdit> clearEdits;
                    for (const auto &[k, v] : res.value->aliases) {
                        clearEdits.push_back(muzaiten::domain::EditGenreAlias{k, std::nullopt, {}});
                    }
                    for (const std::string &g : res.value->ignored) {
                        clearEdits.push_back(muzaiten::domain::EditIgnoredRadioGenre{g, false, false});
                    }
                    runCoreEdits(std::move(clearEdits), std::move(*sharedReply));
                });
            return Json::object();
        }
        runCoreEdits(std::move(edits), std::move(reply));
        return Json::object();
    }

    if (m_core.m_database == nullptr) {
        reply(makeError("Library database is unavailable"));
        return Json::object();
    }
    if (action == "reset" && edits.empty()) {
        const auto current = GenreCuration::legacySettings(*m_core.m_database);
        for (const auto &[k, v] : current.aliases) {
            edits.push_back(muzaiten::domain::EditGenreAlias{k, std::nullopt, {}});
        }
        for (const std::string &g : current.ignored) {
            edits.push_back(muzaiten::domain::EditIgnoredRadioGenre{g, false, false});
        }
    }
    for (const auto &edit : edits) {
        std::string errStd;
        (void)GenreCuration::editLegacySettings(*m_core.m_database, edit, errStd);
        if (!errStd.empty()) {
            reply(makeError(errStd));
            return Json::object();
        }
    }
    publishDomainEvent("library", {"genres"});
    publishDomainEvent("radio", {"genres"});
    replyWithGenreCurationStatus(std::move(reply));
    return Json::object();
}

// ============================================================================
// 11. Audio Analysis & Semantic Search
// ============================================================================


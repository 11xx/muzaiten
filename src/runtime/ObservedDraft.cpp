#include "runtime/QueueSession.h"

#include "db/SettingsStore.h"
#include "extensions/ServiceRouting.h"
#include "musicdata/CodecError.h"
#include "musicdata/TypeId.h"
#include "native/Crypto.h"
#include "native/Json.h"
#include "native/Log.h"
#include "native/Utf8.h"
#include "player/PlayerCore.h"
#include "runtime/ObservedPlayback.h"
#include "runtime/ObservedPlaylists.h"

#include <algorithm>
#include <deque>
#include <span>
#include <unordered_map>
#include <unordered_set>

namespace {
using Object = muzaiten::native::Json;
using Array = muzaiten::native::Json;

std::string oid(const muzaiten::native::Json &row) { return muzaiten::native::getString(row, "occurrence_id"); }
std::string mint() { return muzaiten::musicdata::TypeId::mint("occurrence").format(); }

Object error(const std::string &message, const std::string &code = "invalid-request")
{
    return Object{{"error", code}, {"code", code}, {"message", message}};
}

Object stale()
{
    return error("The queue or playlist changed. Reopen the diff, reset or save a copy.", "stale-precondition");
}

std::string draftKey(const std::string &id) { return "observed.draft." + id; }

Object load(const SettingsStore &state, const std::string &key)
{
    const auto raw = state.setting(key);
    if (raw.empty()) return Object::object();
    const auto decoded = muzaiten::native::fromBase64(raw, false);
    if (!decoded) return Object::object();
    const auto uncompressed = muzaiten::native::zlibUncompressPrefixed(*decoded);
    if (!uncompressed) return Object::object();
    auto parsed = muzaiten::native::parseJsonObject(
        std::string_view(reinterpret_cast<const char *>(uncompressed->data()), uncompressed->size()));
    return parsed ? std::move(*parsed) : Object::object();
}

bool save(SettingsStore &state, const std::string &key, const Object &value)
{
    if (!value.is_object() || value.empty()) return state.removeSetting(key);
    const auto data = muzaiten::native::zlibCompressPrefixed(muzaiten::native::dumpJson(value), 1);
    return !data.empty() && state.setSetting(key, muzaiten::native::toBase64(data));
}

Object cleanDraft(const Object &record)
{
    return Object{{"base", record},
                  {"items", muzaiten::native::getArrayOrEmpty(record, "items")},
                  {"title", muzaiten::native::getValue(record, "title")}};
}

Object version(const Object &draft)
{
    return Object{{"items", muzaiten::native::getValue(draft, "items")},
                  {"title", muzaiten::native::getValue(draft, "title")}};
}

std::string trackKey(const Track &track)
{
    if (track.extensionListing) return track.extensionListing->key;
    if (auto ref = MediaRef::fromUri(track.path)) return ref->item;
    if (track.localFile) return track.localFile->id;
    if (track.localCatalogue) return track.localCatalogue->recording;
    return track.queueOccurrenceId;
}

Object fromTrack(const Track &track, const std::string &id, const ServiceRoutingTable *routing)
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    const auto ref = MediaRef::fromUri(track.path);
    const auto subject = ref && routing ? routing->derivePlaybackRefs(ref->extensionId, ref->item).subjectRef
                                       : EntityReference{ref ? ref->extensionId : std::string("local"), "track", trackKey(track)};
    const auto service = track.extensionListing ? track.extensionListing->service : subject.service;
    std::string title = display.title.empty() ? track.filename : display.title;
    if (title.empty()) {
        if (ref) {
            title = ref->item;
        } else {
            const auto slash = track.path.rfind('/');
            const std::string fileName = slash != std::string::npos ? track.path.substr(slash + 1) : track.path;
            const auto dot = fileName.rfind('.');
            title = dot != std::string::npos ? fileName.substr(0, dot) : fileName;
        }
    }
    Object row = {
        {"occurrence_id", id},
        {"kind", "track"},
        {"source", Object{{"service", service}, {"item", subject.item}, {"key", trackKey(track)}}},
        {"title", title},
        {"artist", display.artistName},
        {"album", display.albumTitle},
        {"duration_ms", display.durationMs},
    };
    if (track.hasServiceSource()) {
        const std::string extension = ref ? ref->extensionId
            : track.extensionListing ? track.extensionListing->ownerExtension : std::string{};
        row["source_extension"] = extension;
        row["source_account"] = "";
        if (routing && !extension.empty()) {
            const auto owner = ObservedPlayback::activeProvider(*routing, extension);
            const auto route = routing->routeTrack(track);
            const auto media = MediaRef::fromUri(route.uri);
            // Only a proven playback route can turn a live connection into a
            // durable account pin. Queue entries have no catalogue generation.
            if (owner && media && route.status == ServiceRouteResult::Status::Routed
                && route.extensionId == extension && media->extensionId == extension
                && route.connectionId == owner->activeConnectionId && media->item == trackKey(track)) {
                row["source_account"] = owner->activeAccountId;
                row["queue_source"] = true;
                row["item"] = media->item;
            }
        }
    }
    return row;
}

std::string itemKey(const Object &item)
{
    const auto listing = muzaiten::native::getString(muzaiten::native::getObjectOrEmpty(item, "listing"), "key");
    return listing.empty() ? muzaiten::native::getString(muzaiten::native::getObjectOrEmpty(item, "source"), "key") : listing;
}

std::vector<Track> identities(const Array &rows)
{
    std::vector<Track> out;
    if (!rows.is_array()) return out;
    out.reserve(rows.size());
    for (const auto &row : rows) out.emplace_back().queueOccurrenceId = oid(row);
    return out;
}

Array idsOf(std::span<const Track> tracks)
{
    Array out = Array::array();
    for (const Track &track : tracks) out.push_back(track.queueOccurrenceId);
    return out;
}

std::unordered_map<std::string, Object> indexed(const Array &items)
{
    std::unordered_map<std::string, Object> out;
    if (!items.is_array()) return out;
    out.reserve(items.size());
    for (const auto &v : items) out.insert_or_assign(oid(v), v);
    return out;
}

const Object &lookupIndexed(const std::unordered_map<std::string, Object> &rows, const std::string &key)
{
    static const Object kNull = nullptr;
    const auto it = rows.find(key);
    return it != rows.end() ? it->second : kNull;
}

Array materialize(const std::vector<Track> &order, const Array &base, const Array &live)
{
    auto rows = indexed(base);
    if (live.is_array()) {
        for (const auto &row : live) rows.insert_or_assign(oid(row), row);
    }
    Array result = Array::array();
    result.reserve(order.size());
    for (const auto &track : order) result.push_back(lookupIndexed(rows, track.queueOccurrenceId));
    return result;
}

// Local commits allocate permanent occurrence IDs for additions. Rebind by
// position in the exact submitted result, never by title or recording.
void rebind(Object &draft, const Array &submitted, const Array &saved)
{
    auto links = muzaiten::native::getObjectOrEmpty(draft, "links");
    auto tracks = muzaiten::native::getObjectOrEmpty(draft, "tracks");
    auto rows = muzaiten::native::getArrayOrEmpty(draft, "items");
    auto picks = muzaiten::native::getObjectOrEmpty(draft, "picks");
    std::unordered_map<std::string, Object> changed;
    for (std::size_t i = 0; i < submitted.size() && i < saved.size(); ++i) {
        const auto before = oid(submitted[i]), after = oid(saved[i]);
        changed.insert_or_assign(before, saved[i]);
        if (before == after) continue;
        if (auto movedTrack = tracks.extract(before)) {
            tracks[after] = std::move(*movedTrack);
        }
        if (auto movedPick = picks.extract(before)) {
            picks[after] = std::move(*movedPick);
        }
    }
    for (auto it = links.begin(); it != links.end(); ++it) {
        const std::string target = it.value().is_string() ? it.value().get<std::string>() : std::string{};
        const auto found = changed.find(target);
        if (found != changed.end() && !found->second.empty())
            it.value() = muzaiten::native::getValue(found->second, "occurrence_id");
    }
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto found = changed.find(oid(rows[i]));
        if (found != changed.end() && !found->second.empty()) rows[i] = found->second;
    }
    draft["items"] = std::move(rows);
    draft["links"] = std::move(links);
    draft["tracks"] = std::move(tracks);
    draft["picks"] = std::move(picks);
}

// Only an exact extension of the observed prefix can advance a draft
// automatically. Missing occurrences in a short read are never deletions.
bool advancePrefix(Object &draft, const Object &current)
{
    const auto base = muzaiten::native::getObjectOrEmpty(draft, "base");
    if (muzaiten::native::getValue(base, "revision") == muzaiten::native::getValue(current, "revision")) return true;
    const auto previous = muzaiten::native::getArrayOrEmpty(base, "items"), next = muzaiten::native::getArrayOrEmpty(current, "items");
    if ((muzaiten::native::getBool(base, "complete", false) && (!muzaiten::native::getBool(current, "complete", false) || previous != next))
        || muzaiten::native::getBool(base, "local", false) || next.size() < previous.size()
        || (!muzaiten::native::getString(base, "ordering").empty() && muzaiten::native::getValue(current, "ordering") != muzaiten::native::getValue(base, "ordering"))
        || muzaiten::native::getValue(current, "title") != muzaiten::native::getValue(base, "title")
        || muzaiten::native::getBool(current, "local", false) || muzaiten::native::getString(base, "account").empty()
        || muzaiten::native::getValue(current, "account") != muzaiten::native::getValue(base, "account")
        || muzaiten::native::getValue(current, "extension") != muzaiten::native::getValue(base, "extension")) return false;
    Array prefix = Array::array();
    std::unordered_set<std::string> prefixIds;
    for (std::size_t i = 0; i < previous.size(); ++i) {
        const auto &old = previous[i], &row = next[i];
        if (oid(old) != oid(row) && (muzaiten::native::getString(old, "occurrence_key").empty()
            || muzaiten::native::getValue(old, "occurrence_key") != muzaiten::native::getValue(row, "occurrence_key")
            || itemKey(old) != itemKey(row))) return false;
        prefix.push_back(row);
        prefixIds.insert(oid(row));
    }
    rebind(draft, previous, prefix);
    auto rows = muzaiten::native::getArrayOrEmpty(draft, "items");
    std::size_t insertAt = rows.size();
    if (!prefixIds.empty()) {
        for (std::size_t i = rows.size(); i-- > 0;) {
            if (prefixIds.contains(oid(rows[i]))) {
                insertAt = i + 1;
                break;
            }
        }
    }
    for (std::size_t i = previous.size(); i < next.size(); ++i) {
        rows.insert(rows.begin() + static_cast<std::ptrdiff_t>(insertAt++), next[i]);
    }
    draft["items"] = std::move(rows);
    draft["base"] = current;
    draft.erase("undo");
    return true;
}
} // namespace

std::string QueueSession::observedId() const
{
    return muzaiten::native::getString(muzaiten::native::getObjectOrEmpty(m_observed, "base"), "id");
}

void QueueSession::markDetours(const std::vector<std::string> &ids)
{
    for (const auto &id : ids) {
        if (id.empty()) continue;
        m_explicitEphemeralIds.insert(id);
        m_ephemeralOccurrenceIds.insert(id);
    }
    scheduleQueueStateSave();
}

bool QueueSession::isValidEntryRunId(const std::string &run)
{
    if (run.empty() || run.size() > 64) return false;
    try {
        const auto parsed = muzaiten::musicdata::TypeId::parse(run);
        return parsed.prefix == "run" && parsed.format() == run;
    } catch (const muzaiten::musicdata::CodecError &) {
        return false;
    }
}

bool QueueSession::isValidEntryVia(const std::string &via)
{
    if (via.empty() || via.size() > 128) return false;
    if (via == "autoplay" || via == "radio") return true;
    int dotCount = 0;
    bool segmentStart = true;
    for (const unsigned char u : via) {
        if (u == '.') {
            if (segmentStart) return false;
            ++dotCount;
            segmentStart = true;
            continue;
        }
        const bool lower = u >= 'a' && u <= 'z';
        const bool digit = u >= '0' && u <= '9';
        if (segmentStart) {
            if (!lower) return false;
            segmentStart = false;
        } else if (!lower && !digit && u != '-') {
            return false;
        }
    }
    return dotCount >= 1 && !segmentStart;
}

void QueueSession::beginGeneratedBatch(const std::string &via, bool newRun)
{
    if (!via.empty()) {
        if (isValidEntryVia(via)) m_autoplayVia = via;
        else m_autoplayVia.clear();
    }
    if (newRun && !m_autoplayRun.empty()) {
        m_autoplayRun.clear();
        autoplayRunChanged();
    }
}

void QueueSession::resetAutoplayRun()
{
    m_autoplayVia.clear();
    if (!m_autoplayRun.empty()) {
        m_autoplayRun.clear();
        autoplayRunChanged();
    }
}

std::optional<muzaiten::domain::EntryProvenanceInput> QueueSession::entryProvenanceForTrack(const Track &track) const
{
    using muzaiten::domain::EntryProvenanceInput;
    const std::string &qid = track.queueOccurrenceId;
    if (!qid.empty() && m_generatedIds.contains(qid)) {
        EntryProvenanceInput prov;
        prov.act = "listener";
        if (const auto it = m_generatedProvenance.find(qid);
            it != m_generatedProvenance.end()) {
            if (isValidEntryVia(it->second.first)) prov.via = it->second.first;
            if (isValidEntryRunId(it->second.second)) prov.run = it->second.second;
        }
        return prov;
    }
    return EntryProvenanceInput{"listener", std::nullopt, std::nullopt};
}

std::optional<muzaiten::domain::EntryProvenanceInput> QueueSession::queueEntryProvenanceForTrack(const Track &track) const
{
    using muzaiten::domain::EntryProvenanceInput;
    const std::string &qid = track.queueOccurrenceId;
    if (qid.empty() || !m_generatedIds.contains(qid))
        return std::nullopt;
    EntryProvenanceInput prov;
    prov.act = "generated";
    if (const auto it = m_generatedProvenance.find(qid);
        it != m_generatedProvenance.end()) {
        if (isValidEntryVia(it->second.first)) prov.via = it->second.first;
        if (isValidEntryRunId(it->second.second)) prov.run = it->second.second;
    }
    return prov;
}

void QueueSession::markGenerated(const std::vector<std::string> &ids)
{
    // Exact IDs supersede the path fallback for the same injection batch.
    m_pendingEphemeralPaths.clear();
    markDetours(ids);
    bool anyAdded = false;
    for (const auto &id : ids) {
        if (!id.empty()) {
            m_generatedIds.insert(id);
            anyAdded = true;
        }
    }
    if (anyAdded) {
        bool runChanged = false;
        if (!isValidEntryRunId(m_autoplayRun)) {
            m_autoplayRun = muzaiten::musicdata::TypeId::mint("run").format();
            runChanged = true;
        }
        const std::string via = isValidEntryVia(m_autoplayVia)
            ? m_autoplayVia
            : (m_queueSourceKind == "radio" ? std::string("radio") : std::string("autoplay"));
        for (const auto &id : ids) {
            if (!id.empty()) m_generatedProvenance.insert_or_assign(id, std::pair{via, m_autoplayRun});
        }
        if (runChanged) autoplayRunChanged();
    }
}

void QueueSession::linkObserved(const Object &record, const std::vector<std::string> &occurrenceKeys,
                                const std::vector<std::ptrdiff_t> &sourceRows, bool exactOccurrences)
{
    const auto &queue = m_player.queue();
    const auto id = muzaiten::native::getString(record, "id");
    if (id.empty() || muzaiten::native::getString(record, "revision").empty() || queue.empty()
        || queue.size() != occurrenceKeys.size()) return;
    auto draft = load(m_state, draftKey(id));
    if (draft.empty()) draft = cleanDraft(record);
    else if (!advancePrefix(draft, record)) return;
    // Saved playback selects by draft occurrence and position. A catalogue
    // selection describes the service page and may include deleted rows or
    // precede a move. Keep that queue independent of a conflicting draft.
    const auto items = muzaiten::native::getArrayOrEmpty(draft, "items");
    if (!exactOccurrences && items != muzaiten::native::getArrayOrEmpty(record, "items")) return;
    Object links = Object::object(), tracks = Object::object();
    std::unordered_map<std::string, int> positions;
    std::unordered_map<std::string, std::deque<int>> withoutKey;
    for (int i = 0; i < static_cast<int>(items.size()); ++i) {
        const auto &item = items[static_cast<std::size_t>(i)];
        const auto key = muzaiten::native::getString(item, "occurrence_key");
        if (key.empty()) withoutKey[itemKey(item)].push_back(i);
        else positions.insert_or_assign(key, i);
    }
    std::unordered_set<std::string> used;
    for (std::size_t i = 0; i < queue.size(); ++i) {
        const auto &track = queue[i];
        int pos = -1;
        if (const auto posIt = positions.find(occurrenceKeys[i]); posIt != positions.end())
            pos = posIt->second;
        const std::ptrdiff_t source = i < sourceRows.size() ? sourceRows[i] : -1;
        if (exactOccurrences) {
            if (source < 0 || static_cast<std::size_t>(source) >= items.size()
                || oid(items[static_cast<std::size_t>(source)]) != occurrenceKeys[i]) return;
            pos = static_cast<int>(source);
        } else if (occurrenceKeys[i].empty()) {
            auto &candidates = withoutKey[trackKey(track)];
            bool matchedSource = false;
            if (source >= 0 && static_cast<std::size_t>(source) < items.size()
                && !muzaiten::native::getBool(record, "local", false)) {
                if (const auto candIt = std::ranges::find(candidates, static_cast<int>(source)); candIt != candidates.end()) {
                    candidates.erase(candIt);
                    pos = static_cast<int>(source);
                    matchedSource = true;
                }
            }
            if (!matchedSource && !candidates.empty() && (candidates.size() == 1 || queue.size() == items.size())) {
                pos = candidates.front();
                candidates.pop_front();
            }
        }
        if (pos < 0) return;
        const auto &item = items[static_cast<std::size_t>(pos)];
        const auto rowId = oid(item);
        if (rowId.empty() || used.contains(rowId) || itemKey(item) != trackKey(track)) return;
        used.insert(rowId);
        links[track.queueOccurrenceId] = rowId;
        tracks[rowId] = snapshotTrackToJson(track, true, true);
    }
    ensureCurrentQueueIdentity();
    draft["queue"] = m_queueId;
    draft["links"] = std::move(links);
    draft["tracks"] = std::move(tracks);
    draft["order"] = idsOf(queue);
    m_observed = std::move(draft);
    saveObservedQueue();
    sourceChanged();
}

std::string QueueSession::appendObservedPage(const ObservedPlaylists &store, const std::string &id, const std::string &revision,
                                             Object page, const std::vector<std::string> &addedIds,
                                             const std::vector<std::ptrdiff_t> &sourceRows)
{
    const auto skip = [&] {
        if (hasObservedLink()) markDetours(addedIds);
        return std::string{};
    };
    const Object *pageItemsPtr = muzaiten::native::findField(page, "items");
    if (id.empty() || revision.empty() || muzaiten::native::getString(page, "kind") != "item"
        || muzaiten::native::getString(muzaiten::native::getObjectOrEmpty(page, "item"), "kind") != "playlist"
        || muzaiten::native::getString(page, "collection_kind") != "finite"
        || muzaiten::native::getBool(page, "detail_dynamic", false) || !pageItemsPtr || !pageItemsPtr->is_array()) return skip();

    // The cursor descends from the route's observation. The saved head can
    // instead be a longer read or a pinned local edit.
    const auto parent = store.read(id, revision);
    const auto session = muzaiten::native::getObjectOrEmpty(page, "session");
    const auto root = muzaiten::native::getObjectOrEmpty(muzaiten::native::getObjectOrEmpty(page, "item"), "source");
    const auto parentRoot = muzaiten::native::getObjectOrEmpty(muzaiten::native::getObjectOrEmpty(parent, "item"), "source");
    const auto routing = m_serviceRouting ? m_serviceRouting() : nullptr;
    if (!routing || !ObservedPlayback::bindObservation(page, *routing)
        || parent.empty() || muzaiten::native::getString(parent, "latest_observation") != revision
        || muzaiten::native::getBool(parent, "local", false) || muzaiten::native::getBool(parent, "complete", false)
        || muzaiten::native::getBool(parent, "recovery", false)
        || muzaiten::native::getString(parent, "collection_kind") == "generated"
        || muzaiten::native::getValue(parent, "extension") != muzaiten::native::getValue(session, "extension_id")
        || muzaiten::native::getValue(parent, "account") != muzaiten::native::getValue(page, "account_pin")
        || muzaiten::native::getValue(parent, "connection_id") != muzaiten::native::getValue(session, "connection_id")
        || muzaiten::native::getValue(parent, "generation") != muzaiten::native::getValue(session, "connection_generation")
        || muzaiten::native::getValue(parent, "service") != muzaiten::native::getValue(root, "service")
        || muzaiten::native::getValue(parent, "key") != muzaiten::native::getValue(root, "key")
        || muzaiten::native::getValue(parentRoot, "item") != muzaiten::native::getValue(root, "item")
        || (!muzaiten::native::getString(parent, "ordering").empty()
            && muzaiten::native::getValue(parent, "ordering") != muzaiten::native::getValue(page, "ordering")))
        return skip();

    auto cumulative = muzaiten::native::getArrayOrEmpty(parent, "items");
    const auto offset = static_cast<std::ptrdiff_t>(cumulative.size());
    for (const auto &row : *pageItemsPtr) cumulative.push_back(row);
    page["items"] = std::move(cumulative);
    page["item"] = muzaiten::native::getValue(parent, "item");
    std::string reason;
    const auto observation = store.observe(page, &reason, revision);
    if (observation.empty()) {
        muzaiten::native::logWarnf("Could not save queue playlist observation: %s", reason.c_str());
        return skip();
    }
    const auto accepted = muzaiten::native::getString(observation, "revision");
    const auto &queue = m_player.queue();
    const auto queueSize = static_cast<std::ptrdiff_t>(queue.size());
    std::ptrdiff_t first = queueSize;
    if (!addedIds.empty()) first = m_player.indexOfOccurrence(addedIds.front());
    if (observedId() == id && first >= 0 && first + static_cast<std::ptrdiff_t>(addedIds.size()) <= queueSize
        && addedIds.size() == sourceRows.size()
        && idsOf(std::span(queue).subspan(static_cast<std::size_t>(first), addedIds.size()))
            == muzaiten::native::toJsonStringArray(addedIds)) {
        // Reconcile any pending user edits before extending the projection.
        syncObservedQueue(first, static_cast<std::ptrdiff_t>(addedIds.size()));
        const auto current = store.read(id);
        if (advancePrefix(m_observed, current)) {
            const auto items = muzaiten::native::getArrayOrEmpty(observation, "items");
            const auto known = indexed(muzaiten::native::getArrayOrEmpty(current, "items"));
            auto links = muzaiten::native::getObjectOrEmpty(m_observed, "links");
            auto tracks = muzaiten::native::getObjectOrEmpty(m_observed, "tracks");
            for (std::size_t i = 0; i < addedIds.size(); ++i) {
                const auto &track = queue.at(static_cast<std::size_t>(first) + i);
                const auto row = sourceRows.at(i);
                const auto key = row >= 0 && row < static_cast<std::ptrdiff_t>(items.size()) - offset
                    ? oid(items[static_cast<std::size_t>(offset + row)]) : std::string{};
                const auto knownIt = known.find(key);
                if (knownIt == known.end() || tracks.contains(key) || itemKey(knownIt->second) != trackKey(track)) {
                    markDetours({addedIds.at(i)});
                    continue;
                }
                links[addedIds.at(i)] = key;
                tracks[key] = snapshotTrackToJson(track, true, true);
            }
            m_observed["links"] = std::move(links);
            m_observed["tracks"] = std::move(tracks);
            m_observed["order"] = idsOf(queue);
            scheduleQueueStateSave();
        } else markDetours(addedIds);
    } else if (hasObservedLink()) markDetours(addedIds);
    playlistItemsChanged();
    return accepted;
}

// Keep non-playing rows in the draft. Only a previously projected occurrence
// can be removed by a native queue edit.
void QueueSession::syncObservedQueue(std::ptrdiff_t skipStart, std::ptrdiff_t skipCount)
{
    if (!hasObservedLink()) return;
    const auto &fullQueue = m_player.queue();
    const auto fullSize = static_cast<std::ptrdiff_t>(fullQueue.size());
    std::vector<Track> filtered;
    std::span<const Track> queue = fullQueue;
    if (skipCount > 0) {
        const std::ptrdiff_t start = std::clamp(skipStart, std::ptrdiff_t{0}, fullSize);
        const std::ptrdiff_t end = std::clamp(start + skipCount, start, fullSize);
        filtered.reserve(static_cast<std::size_t>(fullSize - (end - start)));
        for (std::ptrdiff_t i = 0; i < start; ++i) filtered.push_back(fullQueue.at(static_cast<std::size_t>(i)));
        for (std::ptrdiff_t i = end; i < fullSize; ++i) filtered.push_back(fullQueue.at(static_cast<std::size_t>(i)));
        queue = filtered;
    }
    const auto order = idsOf(queue);
    if (order == muzaiten::native::getArrayOrEmpty(m_observed, "order")) return;

    auto links = muzaiten::native::getObjectOrEmpty(m_observed, "links");
    auto tracks = muzaiten::native::getObjectOrEmpty(m_observed, "tracks");
    auto picks = muzaiten::native::getObjectOrEmpty(m_observed, "picks");
    auto rows = muzaiten::native::getArrayOrEmpty(m_observed, "items");
    auto byId = indexed(rows);
    const auto original = indexed(muzaiten::native::getArrayOrEmpty(muzaiten::native::getObjectOrEmpty(m_observed, "base"), "items"));
    std::unordered_set<std::string> projected, present;
    for (const auto &v : muzaiten::native::getArrayOrEmpty(m_observed, "order")) {
        const std::string key = v.is_string() ? v.get<std::string>() : std::string{};
        const auto id = muzaiten::native::getString(links, key);
        if (!id.empty()) projected.insert(id);
    }
    std::vector<std::string> ordered;
    for (const auto &track : queue) {
        const std::string &qid = track.queueOccurrenceId;
        auto id = muzaiten::native::getString(links, qid);
        if (id.empty()) {
            if (m_ephemeralOccurrenceIds.contains(qid) && !m_generatedIds.contains(qid)) continue;
            id = mint();
            links[qid] = id;
            tracks[id] = snapshotTrackToJson(track, true, true);
            if (m_generatedIds.contains(qid)) picks[id] = true;
        }
        if (!byId.contains(id)) {
            const auto origIt = original.find(id);
            byId.insert_or_assign(id, origIt != original.end() ? origIt->second
                : fromTrack(track, id, m_serviceRouting ? m_serviceRouting().get() : nullptr));
        }
        ordered.push_back(id);
        present.insert(id);
    }
    Array updated = Array::array();
    std::size_t cursor = 0;
    for (const auto &row : rows) {
        const auto id = oid(row);
        if (!projected.contains(id) && !present.contains(id)) {
            updated.push_back(row);
            continue;
        }
        if (!present.contains(id)) continue;
        while (cursor < ordered.size()) {
            const auto &next = ordered[cursor++];
            updated.push_back(lookupIndexed(byId, next));
            if (projected.contains(next)) break;
        }
    }
    while (cursor < ordered.size()) updated.push_back(lookupIndexed(byId, ordered[cursor++]));
    if (updated != rows) m_observed["undo"] = version(m_observed);
    m_observed["items"] = std::move(updated);
    m_observed["links"] = std::move(links);
    m_observed["tracks"] = std::move(tracks);
    m_observed["picks"] = std::move(picks);
    m_observed["order"] = order;
}

void QueueSession::saveObservedQueue()
{
    if (!hasObservedLink()) return;
    syncObservedQueue();
    if (m_observed == m_savedObserved) return;
    if (save(m_state, "queue.observed", m_observed)) m_savedObserved = m_observed;
    else failed("Could not save the linked queue draft");
}

void QueueSession::restoreObservedQueue()
{
    const auto saved = load(m_state, "queue.observed");
    if (saved.empty() || muzaiten::native::getString(saved, "queue") != m_queueId) return;
    m_observed = m_savedObserved = saved;
    const auto links = muzaiten::native::getObjectOrEmpty(saved, "links"), picks = muzaiten::native::getObjectOrEmpty(saved, "picks");
    for (const auto &track : m_player.queue()) {
        const auto linkTarget = muzaiten::native::getString(links, track.queueOccurrenceId);
        if (!linkTarget.empty() && picks.contains(linkTarget))
            m_generatedIds.insert(track.queueOccurrenceId);
    }
    if (muzaiten::native::getArrayOrEmpty(saved, "order") != idsOf(m_player.queue())) {
        // The settings mirror and queue store can reach disk independently.
        // Keep the review recoverable without interpreting a torn save as edits.
        m_observed["order"] = idsOf(m_player.queue());
        unlinkObservedQueue();
    }
}

void QueueSession::unlinkObservedQueue()
{
    // A changed queue identity or a torn restore cannot retain the link.
    if (!detachObservedQueue()) m_observed = m_savedObserved = Object::object();
}

bool QueueSession::detachObservedQueue()
{
    if (!hasObservedLink()) return true;
    syncObservedQueue();
    const Object stashed = m_observed;
    if (!commitDetachedObservedStash(stashed, /*removeObservedSetting=*/true)) return false;
    m_observed = m_savedObserved = Object::object();
    sourceChanged();
    return true;
}

bool QueueSession::commitDetachedObservedStash(const Object &stashedObserved, bool removeObservedSetting)
{
    if (!stashedObserved.is_object() || stashedObserved.empty()) return true;
    auto draft = stashedObserved;
    const auto id = muzaiten::native::getString(muzaiten::native::getObjectOrEmpty(draft, "base"), "id");
    draft.erase("queue");
    draft.erase("order");
    draft.erase("links");
    draft.erase("tracks");
    const auto key = draftKey(id);
    if (version(draft) == version(muzaiten::native::getObjectOrEmpty(draft, "base")) && !draft.contains("undo"))
        draft = Object::object();
    if (!save(m_state, key, draft)) {
        failed("Could not save the playlist draft");
        return false;
    }
    if ((removeObservedSetting || !hasObservedLink()) && !m_state.removeSetting("queue.observed")) {
        failed("Could not save the playlist draft");
        return false;
    }
    return true;
}

QueueSession::RadioRollbackStash QueueSession::captureRadioRollbackStash()
{
    if (hasObservedLink()) syncObservedQueue();
    RadioRollbackStash stash;
    stash.queueId = m_queueId;
    stash.sourceKind = m_queueSourceKind;
    stash.sourcePlaylistId = m_queueSourcePlaylistId;
    stash.sourceName = m_queueSourceName;
    stash.sourcePlaylistCoreId = m_queueSourcePlaylistCoreId;
    stash.playlistSyncMode = m_playlistSyncMode;
    stash.playlistLinks = m_playlistLinks;
    stash.playlistLeftOut = m_playlistLeftOut;
    stash.basePlaylistTracks = m_basePlaylistTracks;
    stash.ephemeralOccurrenceIds = m_ephemeralOccurrenceIds;
    stash.explicitEphemeralIds = m_explicitEphemeralIds;
    stash.generatedIds = m_generatedIds;
    stash.autoplayRun = m_autoplayRun;
    stash.autoplayVia = m_autoplayVia;
    stash.generatedProvenance = m_generatedProvenance;
    stash.observed = m_observed;
    stash.savedObserved = m_savedObserved;
    stash.hadObservedLink = hasObservedLink();

    const bool hadSourceChange = stash.hadObservedLink || m_queueSourceKind != "queue"
        || m_queueSourcePlaylistId != 0 || !m_queueSourcePlaylistCoreId.empty() || !m_queueSourceName.empty();
    const bool hadRun = !m_autoplayRun.empty();
    // Detach observed link, backing playlist identity, and generated marks in
    // memory only; persistent draft detachment is deferred until commit.
    m_observed = Object::object();
    m_savedObserved = Object::object();
    m_queueSourceKind = "queue";
    m_queueSourcePlaylistId = 0;
    m_queueSourceName.clear();
    m_queueSourcePlaylistCoreId.clear();
    m_playlistLinks.clear();
    m_playlistLeftOut.clear();
    m_basePlaylistTracks.clear();
    m_ephemeralOccurrenceIds.clear();
    m_explicitEphemeralIds.clear();
    m_generatedIds.clear();
    m_autoplayRun.clear();
    m_autoplayVia.clear();
    m_generatedProvenance.clear();
    if (hadSourceChange) sourceChanged();
    if (hadRun) autoplayRunChanged();
    return stash;
}

void QueueSession::restoreRadioRollbackStash(const RadioRollbackStash &stash)
{
    const bool runChanged = m_autoplayRun != stash.autoplayRun;
    m_queueId = stash.queueId;
    m_queueSourceKind = stash.sourceKind;
    m_queueSourcePlaylistId = stash.sourcePlaylistId;
    m_queueSourceName = stash.sourceName;
    m_queueSourcePlaylistCoreId = stash.sourcePlaylistCoreId;
    m_playlistSyncMode = stash.playlistSyncMode;
    m_playlistLinks = stash.playlistLinks;
    m_playlistLeftOut = stash.playlistLeftOut;
    m_basePlaylistTracks = stash.basePlaylistTracks;
    m_ephemeralOccurrenceIds = stash.ephemeralOccurrenceIds;
    m_explicitEphemeralIds = stash.explicitEphemeralIds;
    m_generatedIds = stash.generatedIds;
    m_autoplayRun = stash.autoplayRun;
    m_autoplayVia = stash.autoplayVia;
    m_generatedProvenance = stash.generatedProvenance;
    m_observed = stash.observed;
    m_savedObserved = stash.savedObserved;
    scheduleQueueStateSave();
    sourceChanged();
    if (runChanged) autoplayRunChanged();
}

void QueueSession::projectObservedQueue(const std::string &actor)
{
    const auto links = muzaiten::native::getObjectOrEmpty(m_observed, "links");
    const auto tracks = muzaiten::native::getObjectOrEmpty(m_observed, "tracks");
    const auto current = m_player.queue();
    std::unordered_map<std::string, int> positions;
    std::vector<std::pair<int, Track>> detours;
    for (int i = 0; i < static_cast<int>(current.size()); ++i) {
        const auto id = muzaiten::native::getString(links, current[static_cast<std::size_t>(i)].queueOccurrenceId);
        if (id.empty()) detours.push_back({i, current[static_cast<std::size_t>(i)]});
        else positions.insert_or_assign(id, i);
    }
    std::vector<Track> result;
    for (const auto &row : muzaiten::native::getArrayOrEmpty(m_observed, "items")) {
        const auto id = oid(row);
        if (const auto posIt = positions.find(id); posIt != positions.end())
            result.push_back(current[static_cast<std::size_t>(posIt->second)]);
        else if (tracks.contains(id))
            result.push_back(snapshotTrackFromJson(tracks[id]));
    }
    for (const auto &[index, track] : detours) {
        result.insert(result.begin() + std::min(static_cast<int>(result.size()), index), track);
    }
    if (idsOf(result) != idsOf(current))
        m_player.resetQueue(result, -1, -1, PlayerCore::QueueResetIntent::DerivedEdit, actor, true);
    m_observed["order"] = idsOf(m_player.queue());
}

Object QueueSession::observedDiff(const ObservedPlaylists &store, const Object &args, const std::string &actor)
{
    const auto id = muzaiten::native::getString(args, "id");
    const bool linked = hasObservedLink() && (id.empty() || id == observedId());
    const auto target = linked ? observedId() : id;
    if (target.empty()) return error("Queue is not linked to an observed playlist", "no-linked-playlist");
    const auto action = muzaiten::native::getString(args, "action", "read");
    const auto name = muzaiten::native::trimUnicode(muzaiten::native::getString(args, "name"));
    std::string reason;
    const auto current = store.read(target, {}, &reason);
    if (current.empty()) return error(reason.empty() ? std::string("Playlist not found") : reason, "not-found");
    if (linked) syncObservedQueue();
    auto draft = linked ? m_observed : load(m_state, draftKey(target));
    if (draft.empty()) draft = cleanDraft(current);
    const bool outdated = !advancePrefix(draft, current);
    const auto base = muzaiten::native::getObjectOrEmpty(draft, "base");
    const auto before = muzaiten::native::getArrayOrEmpty(base, "items");
    auto rows = muzaiten::native::getArrayOrEmpty(draft, "items");
    auto title = muzaiten::native::getString(draft, "title");
    const auto picks = muzaiten::native::getObjectOrEmpty(draft, "picks");
    const auto baseline = identities(before), live = identities(rows);
    const auto diff = computeQueuePlaylistDiff(baseline, live, {}, -1, -1, false, true);
    Array hunks = Array::array();
    std::unordered_set<int> recommended, defaults;
    for (const auto &h : diff.hunks) {
        const auto &item = h.liveIndex >= 0 ? rows[static_cast<std::size_t>(h.liveIndex)]
                                            : before[static_cast<std::size_t>(h.baseIndex)];
        const std::string kind = h.baseIndex < 0 ? "add" : h.liveIndex < 0 ? "remove" : "move";
        const bool recommendation = h.baseIndex < 0 && picks.contains(h.occurrenceId);
        if (recommendation) recommended.insert(h.id);
        else defaults.insert(h.id);
        hunks.push_back(Object{
            {"id", h.id}, {"kind", kind}, {"from", h.baseIndex}, {"to", h.liveIndex},
            {"title", muzaiten::native::getValue(item, "title")}, {"artist", muzaiten::native::getValue(item, "artist")},
            {"occurrence_id", h.occurrenceId},
            {"recommendation", recommendation}, {"selected", !recommendation},
        });
    }
    const int rename = int(hunks.size()) + 1;
    if (title != muzaiten::native::getString(base, "title")) {
        defaults.insert(rename);
        hunks.push_back(Object{
            {"id", rename}, {"kind", "rename"}, {"title", title},
            {"from", -1}, {"to", -1}, {"selected", true}, {"recommendation", false},
        });
    }
    const Array basis = linked
        ? Array::array({target, muzaiten::native::getValue(base, "revision"), muzaiten::native::getValue(current, "revision"),
                        title, linked, m_queueId,
                        std::to_string(m_player.queueRevision()), idsOf(m_player.queue()), rows, before, hunks})
        : Array::array({target, muzaiten::native::getValue(base, "revision"), muzaiten::native::getValue(current, "revision"),
                        title, linked, rows, before, hunks});
    const std::string basisJson = muzaiten::native::dumpJson(basis);
    const auto token = muzaiten::native::sha256Hex(basisJson);
    auto out = base;
    out["linked"] = linked;
    out["stale"] = outdated;
    out["diff_token"] = token;
    out["items"] = rows;
    out["count"] = static_cast<std::int64_t>(rows.size());
    out["title"] = title;
    out["hunks"] = hunks;
    out["can_undo"] = draft.contains("undo");
    const auto latest = muzaiten::native::getString(current, "latest_observation");
    const bool canFollow = !outdated && !linked && hunks.empty() && muzaiten::native::getBool(current, "local", false)
        && !muzaiten::native::getBool(current, "independent", false) && !latest.empty();
    if (action == "read") {
        if (canFollow) {
            const auto source = store.read(target, latest);
            if (muzaiten::native::getBool(source, "complete", false) && !muzaiten::native::getBool(source, "recovery", false)
                && muzaiten::native::getString(source, "collection_kind") == "finite") {
                out["follow_observation"] = latest;
                out["follow_title"] = muzaiten::native::getValue(source, "title");
                out["follow_count"] = muzaiten::native::getValue(source, "count");
            }
        }
        return out;
    }
    const bool directAddSupplied = action == "add"
        && (args.contains("items") || args.contains("tracks") || args.contains("paths")
            || args.contains("track") || args.contains("path"));
    if ((!directAddSupplied || args.contains("diff_token")) && token != muzaiten::native::getString(args, "diff_token"))
        return stale();
    if (action == "follow") {
        if (!canFollow || muzaiten::native::getString(args, "observation") != latest) return stale();
        const auto saved = store.follow(target, muzaiten::native::getString(current, "revision"), latest, &reason);
        if (saved.empty()) return error(reason, "playlist-error");
        playlistItemsChanged();
        if (!save(m_state, draftKey(target), Object::object())) return error("Playlist updated. Reload the draft.");
        return observedDiff(store, Object{{"id", target}}, actor);
    }
    if (action == "detach" && linked) {
        if (!detachObservedQueue()) return error("Could not save the playlist draft", "playlist-error");
        return Object{{"accepted", true}};
    }
    if (outdated && action != "reset" && action != "fork") return stale();

    std::unordered_set<int> selected;
    if (const Object *hunkIds = muzaiten::native::findField(args, "hunk_ids")) {
        if (!hunkIds->is_array()) return error("Expected an array of changes");
        for (const auto &v : *hunkIds) {
            const int n = static_cast<int>(muzaiten::native::getInt64(v).value_or(-1));
            if (!defaults.contains(n) && !recommended.contains(n)) return stale();
            selected.insert(n);
        }
    } else if (action == "fork") {
        for (int idVal : defaults) selected.insert(idVal);
    }
    if (muzaiten::native::getBool(args, "include_recommendations", false)) {
        for (int idVal : recommended) selected.insert(idVal);
    }
    if ((action == "apply" || action == "revert") && selected.empty())
        return error("Choose changes to review");
    const auto prior = version(draft);
    bool project = linked;
    if (action == "apply" || action == "fork" || action == "preview") {
        auto result = materialize(applySelectedDiffHunks(baseline, live, diff, selected), before, rows);
        const auto resultTitle = selected.contains(rename) ? title : muzaiten::native::getString(base, "title");
        if (action == "preview") {
            if (!muzaiten::native::getBool(base, "independent", false)) {
                for (const auto &row : result) {
                    if (row.contains("source_account")
                        && (muzaiten::native::getValue(row, "source_account") != muzaiten::native::getValue(base, "account")
                            || muzaiten::native::getValue(row, "source_extension") != muzaiten::native::getValue(base, "extension")))
                        return error("A selected row belongs to another account", "account-mismatch");
                }
            }
            out["items"] = std::move(result);
            out["count"] = static_cast<std::int64_t>(out["items"].size());
            out["title"] = resultTitle;
            return out;
        }
        if (action == "fork" && name.empty()) return error("Name the copy");
        const auto saved = action == "fork" ? store.fork(name, result, &reason)
            : store.commit(target, muzaiten::native::getString(base, "revision"), result, &reason, resultTitle);
        if (saved.empty()) return error(reason, "playlist-error");
        playlistItemsChanged();
        if (action == "fork") return saved;
        rebind(draft, result, muzaiten::native::getArrayOrEmpty(saved, "items"));
        draft["base"] = saved;
        draft.erase("undo");
        project = false;
    } else {
        const int index = muzaiten::native::getInt(args, "index", -1);
        if (action == "revert") {
            rows = materialize(revertSelectedDiffHunks(baseline, live, diff, selected), before, rows);
            if (selected.contains(rename)) title = muzaiten::native::getString(base, "title");
        } else if (action == "reset") {
            rows = muzaiten::native::getArrayOrEmpty(current, "items");
            title = muzaiten::native::getString(current, "title");
            draft["base"] = current;
        } else if (action == "undo" && draft.contains("undo")) {
            const auto previous = muzaiten::native::getObjectOrEmpty(draft, "undo");
            rows = muzaiten::native::getArrayOrEmpty(previous, "items");
            title = muzaiten::native::getString(previous, "title");
        } else if (action == "rename" && !name.empty()) {
            title = name;
            project = false;
        } else if (action == "remove" && index >= 0 && index < static_cast<int>(rows.size())) {
            rows.erase(rows.begin() + index);
        } else if (action == "move" && index >= 0 && index < static_cast<int>(rows.size())) {
            const int to = muzaiten::native::getInt(args, "to", -1);
            if (to < 0 || to >= static_cast<int>(rows.size())) return error("Invalid destination");
            auto row = std::move(rows[static_cast<std::size_t>(index)]);
            rows.erase(rows.begin() + index);
            rows.insert(rows.begin() + to, std::move(row));
        } else if (action == "add") {
            if (args.contains("queue_index")) {
                const auto rowId = mint();
                const int q = muzaiten::native::getInt(args, "queue_index", -1);
                if (q < 0 || q >= static_cast<int>(m_player.queue().size())) return error("Invalid queue row");
                auto track = m_player.queue().at(static_cast<std::size_t>(q));
                rows.push_back(fromTrack(track, rowId, m_serviceRouting ? m_serviceRouting().get() : nullptr));
                if (linked) {
                    track.queueOccurrenceId = mint();
                    track.queueOccurrenceBody.clear();
                    auto tracks = muzaiten::native::getObjectOrEmpty(draft, "tracks"),
                         links = muzaiten::native::getObjectOrEmpty(draft, "links");
                    tracks[rowId] = snapshotTrackToJson(track, true, true);
                    links[track.queueOccurrenceId] = rowId;
                    draft["tracks"] = std::move(tracks);
                    draft["links"] = std::move(links);
                }
            } else if (directAddSupplied) {
                std::vector<Track> supplied;
                const auto appendEntry = [&](const muzaiten::native::Json &val) -> bool {
                    Track t;
                    if (val.is_string()) {
                        t.path = val.get<std::string>();
                    } else if (val.is_object()) {
                        t.path = muzaiten::native::getString(val, "path");
                        t.title = muzaiten::native::getString(val, "title");
                        t.artistName = muzaiten::native::getString(val, "artist");
                        t.albumTitle = muzaiten::native::getString(val, "album");
                        if (val.contains("duration_ms")) {
                            t.durationMs = muzaiten::native::getInt64(val, "duration_ms", 0);
                        } else if (val.contains("duration_sec")) {
                            t.durationMs = static_cast<std::int64_t>(muzaiten::native::getDouble(val, "duration_sec", 0.0) * 1000.0);
                        }
                        t.extensionConnectionId = muzaiten::native::getString(val, "extension_connection_id");
                        if (t.extensionConnectionId.empty())
                            t.extensionConnectionId = muzaiten::native::getString(val, "connection_id");
                        const std::string recId = muzaiten::native::getString(val, "recording_id");
                        if (!recId.empty()) {
                            t.localCatalogue.emplace();
                            t.localCatalogue->recording = recId;
                        }
                        t.extensionListingId = muzaiten::native::getString(val, "listing_id");
                        const std::string svc = muzaiten::native::getString(val, "extension_service");
                        const std::string key = muzaiten::native::getString(val, "extension_key");
                        if (!svc.empty() && !key.empty()) {
                            TrackListingIdentity lst;
                            lst.service = svc;
                            lst.key = key;
                            lst.ownerExtension = muzaiten::native::getString(val, "extension_owner");
                            lst.accountScoped = muzaiten::native::getBool(val, "extension_account_scoped", false);
                            t.extensionListing = std::move(lst);
                        }
                    } else {
                        return false;
                    }
                    if (t.path.empty() || t.path.find('\0') != std::string::npos) return false;
                    if (isExtensionMedia(t.path) && !MediaRef::fromUri(t.path)) return false;
                    supplied.push_back(std::move(t));
                    return true;
                };
                if (args.contains("items") || args.contains("tracks")) {
                    const std::string_view keyName = args.contains("items") ? "items" : "tracks";
                    const Object *arr = muzaiten::native::findField(args, keyName);
                    if (!arr || !arr->is_array()) return error("Invalid track list");
                    for (const auto &v : *arr) {
                        if (!appendEntry(v)) return error("Invalid track entry");
                    }
                } else if (const Object *pathsArr = muzaiten::native::findField(args, "paths")) {
                    if (!pathsArr->is_array()) return error("Invalid path list");
                    for (const auto &v : *pathsArr) {
                        if (!appendEntry(v)) return error("Invalid track path");
                    }
                } else if (const Object *trackVal = muzaiten::native::findField(args, "track")) {
                    if (!appendEntry(*trackVal)) return error("Invalid track entry");
                } else if (const Object *pathVal = muzaiten::native::findField(args, "path")) {
                    if (!appendEntry(*pathVal)) return error("Invalid track path");
                }
                if (supplied.empty()) return error("No tracks supplied");
                const auto routing = m_serviceRouting ? m_serviceRouting() : std::shared_ptr<const ServiceRoutingTable>{};
                auto tracks = muzaiten::native::getObjectOrEmpty(draft, "tracks");
                auto links = muzaiten::native::getObjectOrEmpty(draft, "links");
                for (Track &track : supplied) {
                    const auto rowId = mint();
                    rows.push_back(fromTrack(track, rowId, routing.get()));
                    if (linked) {
                        track.queueOccurrenceId = mint();
                        track.queueOccurrenceBody.clear();
                        tracks[rowId] = snapshotTrackToJson(track, true, true);
                        links[track.queueOccurrenceId] = rowId;
                    }
                }
                if (linked) {
                    draft["tracks"] = std::move(tracks);
                    draft["links"] = std::move(links);
                }
            } else {
                const auto rowId = mint();
                const auto source = store.read(muzaiten::native::getString(args, "source_id"));
                const auto from = muzaiten::native::getArrayOrEmpty(source, "items");
                if (index < 0 || index >= static_cast<int>(from.size())) return error("Invalid playlist row");
                auto row = from[static_cast<std::size_t>(index)];
                if (!row.contains("source_account") && !muzaiten::native::getString(source, "account").empty()) {
                    row["source_account"] = muzaiten::native::getValue(source, "account");
                    row["source_extension"] = muzaiten::native::getValue(source, "extension");
                }
                row.erase("occurrence_key");
                row.erase("added_at_ms");
                row["occurrence_id"] = rowId;
                rows.push_back(std::move(row));
            }
        } else return error("Invalid draft operation or row");
        draft["items"] = std::move(rows);
        draft["title"] = title;
        if (action == "undo" || outdated) draft.erase("undo");
        else draft["undo"] = prior;
    }
    if (linked) {
        m_observed = std::move(draft);
        if (project) projectObservedQueue(actor);
        scheduleQueueStateSave(true);
    } else if (!save(m_state, draftKey(target),
                     version(draft) == version(muzaiten::native::getObjectOrEmpty(draft, "base")) && !draft.contains("undo")
                         ? Object::object() : draft)) {
        return error("Could not save playlist draft", "playlist-error");
    }
    return observedDiff(store, Object{{"id", target}}, actor);
}

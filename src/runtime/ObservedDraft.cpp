#include "runtime/QueueSession.h"

#include "runtime/JsonQt.h"
#include "db/SettingsStore.h"
#include "extensions/ServiceRouting.h"
#include "musicdata/CodecError.h"
#include "musicdata/TypeId.h"
#include "player/PlayerCore.h"
#include "runtime/ObservedPlaylists.h"
#include "runtime/ObservedPlayback.h"

#include "native/Crypto.h"
#include "native/Log.h"

#include <algorithm>
#include <span>

namespace {
using namespace Qt::StringLiterals;
namespace jsonqt = muzaiten::jsonqt;
using Object = muzaiten::native::Json;
using Array = muzaiten::native::Json;

QString oid(const muzaiten::native::Json &row) { return jsonqt::qstr(row, "occurrence_id"); }
QString mint() { return QString::fromStdString(muzaiten::musicdata::TypeId::mint("occurrence").format()); }

Object error(const QString &message, const QString &code = u"invalid-request"_s)
{
    return Object{{"error", jsonqt::jstr(code)}, {"code", jsonqt::jstr(code)}, {"message", jsonqt::jstr(message)}};
}

Object stale()
{
    return error(u"The queue or playlist changed. Reopen the diff, reset or save a copy."_s, u"stale-precondition"_s);
}

QString draftKey(const QString &id) { return u"observed.draft."_s + id; }

Object load(const SettingsStore &state, const QString &key)
{
    const auto raw = state.setting(key.toStdString());
    if (raw.empty()) return Object::object();
    const QByteArray bytes(raw.data(), static_cast<qsizetype>(raw.size()));
    auto parsed = jsonqt::parseJsonObject(qUncompress(QByteArray::fromBase64(bytes)));
    return parsed ? std::move(*parsed) : Object::object();
}

bool save(SettingsStore &state, const QString &key, const Object &value)
{
    if (!value.is_object() || value.empty()) return state.removeSetting(key.toStdString());
    const auto data = qCompress(jsonqt::toJsonBytes(value), 1);
    return !data.isEmpty() && state.setSetting(key.toStdString(), data.toBase64().toStdString());
}

Object cleanDraft(const Object &record)
{
    return Object{{"base", record},
                  {"items", jsonqt::fieldArray(record, "items")},
                  {"title", jsonqt::fieldValue(record, "title")}};
}

Object version(const Object &draft)
{
    return Object{{"items", jsonqt::fieldValue(draft, "items")},
                  {"title", jsonqt::fieldValue(draft, "title")}};
}

QString trackKey(const Track &track)
{
    if (track.extensionListing) return QString::fromStdString(track.extensionListing->key);
    if (auto ref = MediaRef::fromUri(track.path)) return QString::fromStdString(ref->item);
    if (track.localFile) return QString::fromStdString(track.localFile->id);
    if (track.localCatalogue) return QString::fromStdString(track.localCatalogue->recording);
    return QString::fromStdString(track.queueOccurrenceId);
}

Object fromTrack(const Track &track, const QString &id, const ServiceRoutingTable *routing)
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    const auto ref = MediaRef::fromUri(track.path);
    const auto subject = ref && routing ? routing->derivePlaybackRefs(ref->extensionId, ref->item).subjectRef
                                       : EntityReference{ref ? ref->extensionId : std::string("local"), "track", trackKey(track).toStdString()};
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
        {"occurrence_id", jsonqt::jstr(id)},
        {"kind", "track"},
        {"source", Object{{"service", service}, {"item", subject.item}, {"key", jsonqt::jstr(trackKey(track))}}},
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
            const auto owner = ObservedPlayback::activeProvider(*routing, QString::fromStdString(extension));
            const auto route = routing->routeTrack(track);
            const auto media = MediaRef::fromUri(route.uri);
            // Only a proven playback route can turn a live connection into a
            // durable account pin. Queue entries have no catalogue generation.
            if (owner && media && route.status == ServiceRouteResult::Status::Routed
                && route.extensionId == extension && media->extensionId == extension
                && route.connectionId == owner->activeConnectionId && media->item == trackKey(track).toStdString()) {
                row["source_account"] = owner->activeAccountId;
                row["queue_source"] = true;
                row["item"] = media->item;
            }
        }
    }
    return row;
}

QString itemKey(const Object &item)
{
    const auto listing = jsonqt::qstr(jsonqt::fieldObject(item, "listing"), "key");
    return listing.isEmpty() ? jsonqt::qstr(jsonqt::fieldObject(item, "source"), "key") : listing;
}

std::vector<Track> identities(const Array &rows)
{
    std::vector<Track> out;
    if (!rows.is_array()) return out;
    out.reserve(rows.size());
    for (const auto &row : rows) out.emplace_back().queueOccurrenceId = oid(row).toStdString();
    return out;
}

Array idsOf(std::span<const Track> tracks)
{
    Array out = Array::array();
    for (const Track &track : tracks) out.push_back(track.queueOccurrenceId);
    return out;
}

Object indexed(const Array &items)
{
    Object out = Object::object();
    if (!items.is_array()) return out;
    for (const auto &v : items) out[jsonqt::jstr(oid(v))] = v;
    return out;
}

Array materialize(const std::vector<Track> &order, const Array &base, const Array &live)
{
    auto rows = indexed(base);
    if (live.is_array()) {
        for (const auto &row : live) rows[jsonqt::jstr(oid(row))] = row;
    }
    Array result = Array::array();
    for (const auto &track : order) result.push_back(jsonqt::fieldValue(rows, track.queueOccurrenceId));
    return result;
}

// Local commits allocate permanent occurrence IDs for additions. Rebind by
// position in the exact submitted result, never by title or recording.
void rebind(Object &draft, const Array &submitted, const Array &saved)
{
    auto links = jsonqt::fieldObject(draft, "links");
    auto tracks = jsonqt::fieldObject(draft, "tracks");
    auto rows = jsonqt::fieldArray(draft, "items");
    auto picks = jsonqt::fieldObject(draft, "picks");
    QHash<QString, Object> changed;
    for (size_t i = 0; i < submitted.size() && i < saved.size(); ++i) {
        const auto before = oid(submitted[i]), after = oid(saved[i]);
        changed.insert(before, saved[i]);
        if (before == after) continue;
        const std::string beforeKey = jsonqt::jstr(before);
        const std::string afterKey = jsonqt::jstr(after);
        if (tracks.contains(beforeKey)) {
            tracks[afterKey] = std::move(tracks[beforeKey]);
            tracks.erase(beforeKey);
        }
        if (picks.contains(beforeKey)) {
            picks[afterKey] = std::move(picks[beforeKey]);
            picks.erase(beforeKey);
        }
    }
    for (auto it = links.begin(); it != links.end(); ++it) {
        const auto found = changed.constFind(jsonqt::qstrVal(it.value()));
        if (found != changed.cend() && !found->empty()) it.value() = jsonqt::fieldValue(*found, "occurrence_id");
    }
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto found = changed.constFind(oid(rows[i]));
        if (found != changed.cend() && !found->empty()) rows[i] = *found;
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
    const auto base = jsonqt::fieldObject(draft, "base");
    if (jsonqt::fieldValue(base, "revision") == jsonqt::fieldValue(current, "revision")) return true;
    const auto previous = jsonqt::fieldArray(base, "items"), next = jsonqt::fieldArray(current, "items");
    if ((jsonqt::boolField(base, "complete", false) && (!jsonqt::boolField(current, "complete", false) || previous != next))
        || jsonqt::boolField(base, "local", false) || next.size() < previous.size()
        || (!jsonqt::qstr(base, "ordering").isEmpty() && jsonqt::fieldValue(current, "ordering") != jsonqt::fieldValue(base, "ordering"))
        || jsonqt::fieldValue(current, "title") != jsonqt::fieldValue(base, "title")
        || jsonqt::boolField(current, "local", false) || jsonqt::qstr(base, "account").isEmpty()
        || jsonqt::fieldValue(current, "account") != jsonqt::fieldValue(base, "account")
        || jsonqt::fieldValue(current, "extension") != jsonqt::fieldValue(base, "extension")) return false;
    Array prefix = Array::array();
    QSet<QString> prefixIds;
    for (size_t i = 0; i < previous.size(); ++i) {
        const auto &old = previous[i], &row = next[i];
        if (oid(old) != oid(row) && (jsonqt::qstr(old, "occurrence_key").isEmpty()
            || jsonqt::fieldValue(old, "occurrence_key") != jsonqt::fieldValue(row, "occurrence_key")
            || itemKey(old) != itemKey(row))) return false;
        prefix.push_back(row);
        prefixIds.insert(oid(row));
    }
    rebind(draft, previous, prefix);
    auto rows = jsonqt::fieldArray(draft, "items");
    size_t insertAt = rows.size();
    if (!prefixIds.isEmpty()) {
        for (size_t i = rows.size(); i-- > 0;) {
            if (prefixIds.contains(oid(rows[i]))) {
                insertAt = i + 1;
                break;
            }
        }
    }
    for (size_t i = previous.size(); i < next.size(); ++i) {
        rows.insert(rows.begin() + static_cast<std::ptrdiff_t>(insertAt++), next[i]);
    }
    draft["items"] = std::move(rows);
    draft["base"] = current;
    draft.erase("undo");
    return true;
}
} // namespace

QString QueueSession::observedId() const
{
    return jsonqt::qstr(jsonqt::fieldObject(m_observed, "base"), "id");
}

void QueueSession::markDetours(const QStringList &ids)
{
    for (const auto &id : ids) {
        if (id.isEmpty()) continue;
        m_explicitEphemeralIds.insert(id);
        m_ephemeralOccurrenceIds.insert(id);
    }
    scheduleQueueStateSave();
}

bool QueueSession::isValidEntryRunId(const QString &run)
{
    if (run.isEmpty() || run.size() > 64) return false;
    try {
        const auto raw = run.toStdString();
        const auto parsed = muzaiten::musicdata::TypeId::parse(raw);
        return parsed.prefix == "run" && parsed.format() == raw;
    } catch (const muzaiten::musicdata::CodecError &) {
        return false;
    }
}

bool QueueSession::isValidEntryVia(const QString &via)
{
    if (via.isEmpty() || via.size() > 128) return false;
    if (via == QLatin1String("autoplay") || via == QLatin1String("radio")) return true;
    int dotCount = 0;
    bool segmentStart = true;
    for (const QChar ch : via) {
        const ushort u = ch.unicode();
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

void QueueSession::beginGeneratedBatch(const QString &via, bool newRun)
{
    if (!via.isEmpty()) {
        if (isValidEntryVia(via)) m_autoplayVia = via;
        else m_autoplayVia.clear();
    }
    if (newRun && !m_autoplayRun.isEmpty()) {
        m_autoplayRun.clear();
        autoplayRunChanged();
    }
}

void QueueSession::resetAutoplayRun()
{
    m_autoplayVia.clear();
    if (!m_autoplayRun.isEmpty()) {
        m_autoplayRun.clear();
        autoplayRunChanged();
    }
}

std::optional<muzaiten::domain::EntryProvenanceInput> QueueSession::entryProvenanceForTrack(const Track &track) const
{
    using muzaiten::domain::EntryProvenanceInput;
    const QString qid = QString::fromStdString(track.queueOccurrenceId);
    if (!qid.isEmpty() && m_generatedIds.contains(qid)) {
        EntryProvenanceInput prov;
        prov.act = "listener";
        if (const auto it = m_generatedProvenance.constFind(qid);
            it != m_generatedProvenance.cend()) {
            if (isValidEntryVia(it->first)) prov.via = it->first.toStdString();
            if (isValidEntryRunId(it->second)) prov.run = it->second.toStdString();
        }
        return prov;
    }
    return EntryProvenanceInput{"listener", std::nullopt, std::nullopt};
}

std::optional<muzaiten::domain::EntryProvenanceInput> QueueSession::queueEntryProvenanceForTrack(const Track &track) const
{
    using muzaiten::domain::EntryProvenanceInput;
    const QString qid = QString::fromStdString(track.queueOccurrenceId);
    if (qid.isEmpty() || !m_generatedIds.contains(qid))
        return std::nullopt;
    EntryProvenanceInput prov;
    prov.act = "generated";
    if (const auto it = m_generatedProvenance.constFind(qid);
        it != m_generatedProvenance.cend()) {
        if (isValidEntryVia(it->first)) prov.via = it->first.toStdString();
        if (isValidEntryRunId(it->second)) prov.run = it->second.toStdString();
    }
    return prov;
}

void QueueSession::markGenerated(const QStringList &ids)
{
    // Exact IDs supersede the path fallback for the same injection batch.
    m_pendingEphemeralPaths.clear();
    markDetours(ids);
    bool anyAdded = false;
    for (const auto &id : ids) {
        if (!id.isEmpty()) {
            m_generatedIds.insert(id);
            anyAdded = true;
        }
    }
    if (anyAdded) {
        bool runChanged = false;
        if (!isValidEntryRunId(m_autoplayRun)) {
            m_autoplayRun = QString::fromStdString(muzaiten::musicdata::TypeId::mint("run").format());
            runChanged = true;
        }
        const QString via = isValidEntryVia(m_autoplayVia)
            ? m_autoplayVia
            : (m_queueSourceKind == QStringLiteral("radio") ? QStringLiteral("radio") : QStringLiteral("autoplay"));
        for (const auto &id : ids) {
            if (!id.isEmpty()) m_generatedProvenance.insert(id, {via, m_autoplayRun});
        }
        if (runChanged) autoplayRunChanged();
    }
}

void QueueSession::linkObserved(const Object &record, const QStringList &occurrenceKeys,
                                const QVector<qsizetype> &sourceRows, bool exactOccurrences)
{
    const auto &queue = m_player.queue();
    const auto id = jsonqt::qstr(record, "id");
    if (id.isEmpty() || jsonqt::qstr(record, "revision").isEmpty() || queue.empty()
        || static_cast<qsizetype>(queue.size()) != occurrenceKeys.size()) return;
    auto draft = load(m_state, draftKey(id));
    if (draft.empty()) draft = cleanDraft(record);
    else if (!advancePrefix(draft, record)) return;
    // Saved playback selects by draft occurrence and position. A catalogue
    // selection describes the service page and may include deleted rows or
    // precede a move. Keep that queue independent of a conflicting draft.
    const auto items = jsonqt::fieldArray(draft, "items");
    if (!exactOccurrences && items != jsonqt::fieldArray(record, "items")) return;
    Object links = Object::object(), tracks = Object::object();
    QHash<QString, int> positions;
    QHash<QString, QList<int>> withoutKey;
    for (int i = 0; i < static_cast<int>(items.size()); ++i) {
        const auto &item = items[static_cast<size_t>(i)];
        const auto key = jsonqt::qstr(item, "occurrence_key");
        if (key.isEmpty()) withoutKey[itemKey(item)].append(i);
        else positions.insert(key, i);
    }
    QSet<QString> used;
    for (int i = 0; i < static_cast<int>(queue.size()); ++i) {
        const auto &track = queue[static_cast<size_t>(i)];
        int pos = positions.value(occurrenceKeys[i], -1);
        if (exactOccurrences) {
            const auto source = sourceRows.value(i, -1);
            if (source < 0 || source >= static_cast<qsizetype>(items.size())
                || oid(items[static_cast<size_t>(source)]) != occurrenceKeys[i]) return;
            pos = int(source);
        } else if (occurrenceKeys[i].isEmpty()) {
            auto &candidates = withoutKey[trackKey(track)];
            const auto source = sourceRows.value(i, -1);
            if (source >= 0 && source < static_cast<qsizetype>(items.size()) && !jsonqt::boolField(record, "local", false)
                && candidates.removeOne(int(source))) pos = int(source);
            else if (!candidates.isEmpty() && (candidates.size() == 1 || queue.size() == items.size()))
                pos = candidates.takeFirst();
        }
        if (pos < 0) return;
        const auto &item = items[static_cast<size_t>(pos)];
        const auto rowId = oid(item);
        if (rowId.isEmpty() || used.contains(rowId) || itemKey(item) != trackKey(track)) return;
        used.insert(rowId);
        links[track.queueOccurrenceId] = jsonqt::jstr(rowId);
        tracks[jsonqt::jstr(rowId)] = snapshotTrackToJson(track, true, true);
    }
    ensureCurrentQueueIdentity();
    draft["queue"] = jsonqt::jstr(m_queueId);
    draft["links"] = std::move(links);
    draft["tracks"] = std::move(tracks);
    draft["order"] = idsOf(queue);
    m_observed = std::move(draft);
    saveObservedQueue();
    sourceChanged();
}

QString QueueSession::appendObservedPage(const ObservedPlaylists &store, const QString &id, const QString &revision,
                                         Object page, const QStringList &addedIds, const QVector<qsizetype> &sourceRows)
{
    const auto skip = [&] {
        if (hasObservedLink()) markDetours(addedIds);
        return QString{};
    };
    const Object *pageItemsPtr = jsonqt::findField(page, "items");
    if (id.isEmpty() || revision.isEmpty() || jsonqt::qstr(page, "kind") != "item"_L1
        || jsonqt::qstr(jsonqt::fieldObject(page, "item"), "kind") != "playlist"_L1
        || jsonqt::qstr(page, "collection_kind") != "finite"_L1
        || jsonqt::boolField(page, "detail_dynamic", false) || !pageItemsPtr || !pageItemsPtr->is_array()) return skip();

    // The cursor descends from the route's observation. The saved head can
    // instead be a longer read or a pinned local edit.
    const auto parent = store.read(id, revision);
    const auto session = jsonqt::fieldObject(page, "session");
    const auto root = jsonqt::fieldObject(jsonqt::fieldObject(page, "item"), "source");
    const auto parentRoot = jsonqt::fieldObject(jsonqt::fieldObject(parent, "item"), "source");
    const auto routing = m_serviceRouting ? m_serviceRouting() : nullptr;
    if (!routing || !ObservedPlayback::bindObservation(page, *routing)
        || parent.empty() || jsonqt::qstr(parent, "latest_observation") != revision
        || jsonqt::boolField(parent, "local", false) || jsonqt::boolField(parent, "complete", false)
        || jsonqt::boolField(parent, "recovery", false)
        || jsonqt::qstr(parent, "collection_kind") == "generated"_L1
        || jsonqt::fieldValue(parent, "extension") != jsonqt::fieldValue(session, "extension_id")
        || jsonqt::fieldValue(parent, "account") != jsonqt::fieldValue(page, "account_pin")
        || jsonqt::fieldValue(parent, "connection_id") != jsonqt::fieldValue(session, "connection_id")
        || jsonqt::fieldValue(parent, "generation") != jsonqt::fieldValue(session, "connection_generation")
        || jsonqt::fieldValue(parent, "service") != jsonqt::fieldValue(root, "service")
        || jsonqt::fieldValue(parent, "key") != jsonqt::fieldValue(root, "key")
        || jsonqt::fieldValue(parentRoot, "item") != jsonqt::fieldValue(root, "item")
        || (!jsonqt::qstr(parent, "ordering").isEmpty() && jsonqt::fieldValue(parent, "ordering") != jsonqt::fieldValue(page, "ordering")))
        return skip();

    auto cumulative = jsonqt::fieldArray(parent, "items");
    const auto offset = static_cast<qsizetype>(cumulative.size());
    for (const auto &row : *pageItemsPtr) cumulative.push_back(row);
    page["items"] = std::move(cumulative);
    page["item"] = jsonqt::fieldValue(parent, "item");
    QString reason;
    const auto observation = store.observe(page, &reason, revision);
    if (observation.empty()) {
        muzaiten::native::logWarnf("Could not save queue playlist observation: %s", qPrintable(reason));
        return skip();
    }
    const auto accepted = jsonqt::qstr(observation, "revision");
    const auto &queue = m_player.queue();
    const auto queueSize = static_cast<qsizetype>(queue.size());
    qsizetype first = queueSize;
    if (!addedIds.isEmpty()) first = m_player.indexOfOccurrence(addedIds.first().toStdString());
    if (observedId() == id && first >= 0 && first + addedIds.size() <= queueSize
        && addedIds.size() == sourceRows.size()
        && idsOf(std::span(queue).subspan(static_cast<size_t>(first), static_cast<size_t>(addedIds.size()))) == jsonqt::toJsonStringArray(addedIds)) {
        // Reconcile any pending user edits before extending the projection.
        syncObservedQueue(first, addedIds.size());
        const auto current = store.read(id);
        if (advancePrefix(m_observed, current)) {
            const auto items = jsonqt::fieldArray(observation, "items");
            const auto known = indexed(jsonqt::fieldArray(current, "items"));
            auto links = jsonqt::fieldObject(m_observed, "links");
            auto tracks = jsonqt::fieldObject(m_observed, "tracks");
            for (qsizetype i = 0; i < addedIds.size(); ++i) {
                const auto &track = queue.at(static_cast<size_t>(first + i));
                const auto row = sourceRows.at(i);
                const auto key = row >= 0 && row < static_cast<qsizetype>(items.size()) - offset
                    ? oid(items[static_cast<size_t>(offset + row)]) : QString{};
                const std::string keyStr = jsonqt::jstr(key);
                if (!known.contains(keyStr) || tracks.contains(keyStr) || itemKey(known[keyStr]) != trackKey(track)) {
                    markDetours({addedIds.at(i)});
                    continue;
                }
                links[jsonqt::jstr(addedIds.at(i))] = keyStr;
                tracks[keyStr] = snapshotTrackToJson(track, true, true);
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
void QueueSession::syncObservedQueue(qsizetype skipStart, qsizetype skipCount)
{
    if (!hasObservedLink()) return;
    const auto &fullQueue = m_player.queue();
    const auto fullSize = static_cast<qsizetype>(fullQueue.size());
    std::vector<Track> filtered;
    std::span<const Track> queue = fullQueue;
    if (skipCount > 0) {
        const qsizetype start = std::clamp(skipStart, qsizetype{0}, fullSize);
        const qsizetype end = std::clamp(start + skipCount, start, fullSize);
        filtered.reserve(static_cast<size_t>(fullSize - (end - start)));
        for (qsizetype i = 0; i < start; ++i) filtered.push_back(fullQueue.at(static_cast<size_t>(i)));
        for (qsizetype i = end; i < fullSize; ++i) filtered.push_back(fullQueue.at(static_cast<size_t>(i)));
        queue = filtered;
    }
    const auto order = idsOf(queue);
    if (order == jsonqt::fieldArray(m_observed, "order")) return;

    auto links = jsonqt::fieldObject(m_observed, "links");
    auto tracks = jsonqt::fieldObject(m_observed, "tracks");
    auto picks = jsonqt::fieldObject(m_observed, "picks");
    auto rows = jsonqt::fieldArray(m_observed, "items");
    auto byId = indexed(rows);
    const auto original = indexed(jsonqt::fieldArray(jsonqt::fieldObject(m_observed, "base"), "items"));
    QSet<QString> projected, present;
    for (const auto &v : jsonqt::fieldArray(m_observed, "order")) {
        const auto id = jsonqt::qstr(links, jsonqt::jstr(jsonqt::qstrVal(v)));
        if (!id.isEmpty()) projected.insert(id);
    }
    QList<QString> ordered;
    for (const auto &track : queue) {
        const std::string &qidStr = track.queueOccurrenceId;
        const QString qid = QString::fromStdString(qidStr);
        auto id = jsonqt::qstr(links, qidStr);
        if (id.isEmpty()) {
            if (m_ephemeralOccurrenceIds.contains(qid) && !m_generatedIds.contains(qid)) continue;
            id = mint();
            const std::string idStr = jsonqt::jstr(id);
            links[qidStr] = idStr;
            tracks[idStr] = snapshotTrackToJson(track, true, true);
            if (m_generatedIds.contains(qid)) picks[idStr] = true;
        }
        const std::string idStr = jsonqt::jstr(id);
        if (!byId.contains(idStr)) {
            byId[idStr] = original.contains(idStr) ? original[idStr]
                : fromTrack(track, id, m_serviceRouting ? m_serviceRouting().get() : nullptr);
        }
        ordered.append(id);
        present.insert(id);
    }
    Array updated = Array::array();
    qsizetype cursor = 0;
    for (const auto &row : rows) {
        const auto id = oid(row);
        if (!projected.contains(id) && !present.contains(id)) {
            updated.push_back(row);
            continue;
        }
        if (!present.contains(id)) continue;
        while (cursor < ordered.size()) {
            const auto &next = ordered[cursor++];
            updated.push_back(jsonqt::fieldValue(byId, jsonqt::jstr(next)));
            if (projected.contains(next)) break;
        }
    }
    while (cursor < ordered.size()) updated.push_back(jsonqt::fieldValue(byId, jsonqt::jstr(ordered[cursor++])));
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
    if (save(m_state, u"queue.observed"_s, m_observed)) m_savedObserved = m_observed;
    else failed(u"Could not save the linked queue draft"_s);
}

void QueueSession::restoreObservedQueue()
{
    const auto saved = load(m_state, u"queue.observed"_s);
    if (saved.empty() || jsonqt::qstr(saved, "queue") != m_queueId) return;
    m_observed = m_savedObserved = saved;
    const auto links = jsonqt::fieldObject(saved, "links"), picks = jsonqt::fieldObject(saved, "picks");
    for (const auto &track : m_player.queue()) {
        const auto linkTarget = jsonqt::qstr(links, track.queueOccurrenceId);
        if (!linkTarget.isEmpty() && picks.contains(jsonqt::jstr(linkTarget)))
            m_generatedIds.insert(QString::fromStdString(track.queueOccurrenceId));
    }
    if (jsonqt::fieldArray(saved, "order") != idsOf(m_player.queue())) {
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
    auto draft = m_observed;
    draft.erase("queue");
    draft.erase("order");
    draft.erase("links");
    draft.erase("tracks");
    const auto key = draftKey(observedId());
    if (version(draft) == version(jsonqt::fieldObject(draft, "base")) && !draft.contains("undo")) draft = Object::object();
    if (!save(m_state, key, draft) || !m_state.removeSetting("queue.observed")) {
        failed(u"Could not save the playlist draft"_s);
        return false;
    }
    m_observed = m_savedObserved = Object::object();
    sourceChanged();
    return true;
}

void QueueSession::projectObservedQueue(const QString &actor)
{
    const auto links = jsonqt::fieldObject(m_observed, "links");
    const auto tracks = jsonqt::fieldObject(m_observed, "tracks");
    const auto current = m_player.queue();
    QHash<QString, int> positions;
    QVector<std::pair<int, Track>> detours;
    for (int i = 0; i < static_cast<int>(current.size()); ++i) {
        const auto id = jsonqt::qstr(links, current[static_cast<size_t>(i)].queueOccurrenceId);
        if (id.isEmpty()) detours.append({i, current[static_cast<size_t>(i)]});
        else positions.insert(id, i);
    }
    std::vector<Track> result;
    for (const auto &row : jsonqt::fieldArray(m_observed, "items")) {
        const auto id = oid(row);
        const std::string idStr = jsonqt::jstr(id);
        if (positions.contains(id)) result.push_back(current[static_cast<size_t>(positions.value(id))]);
        else if (tracks.contains(idStr)) result.push_back(snapshotTrackFromJson(tracks[idStr]));
    }
    for (const auto &[index, track] : detours) {
        result.insert(result.begin() + std::min(static_cast<int>(result.size()), index), track);
    }
    if (idsOf(result) != idsOf(current))
        m_player.resetQueue(result, -1, -1, PlayerCore::QueueResetIntent::DerivedEdit, actor.toStdString(), true);
    m_observed["order"] = idsOf(m_player.queue());
}

Object QueueSession::observedDiff(const ObservedPlaylists &store, const Object &args, const QString &actor)
{
    const auto id = jsonqt::qstr(args, "id");
    const bool linked = hasObservedLink() && (id.isEmpty() || id == observedId());
    const auto target = linked ? observedId() : id;
    if (target.isEmpty()) return error(u"Queue is not linked to an observed playlist"_s, u"no-linked-playlist"_s);
    const auto action = jsonqt::qstr(args, "action", u"read"_s);
    const auto name = jsonqt::qstr(args, "name").trimmed();
    QString reason;
    const auto current = store.read(target, {}, &reason);
    if (current.empty()) return error(reason.isEmpty() ? u"Playlist not found"_s : reason, u"not-found"_s);
    if (linked) syncObservedQueue();
    auto draft = linked ? m_observed : load(m_state, draftKey(target));
    if (draft.empty()) draft = cleanDraft(current);
    const bool outdated = !advancePrefix(draft, current);
    const auto base = jsonqt::fieldObject(draft, "base");
    const auto before = jsonqt::fieldArray(base, "items");
    auto rows = jsonqt::fieldArray(draft, "items");
    auto title = jsonqt::qstr(draft, "title");
    const auto picks = jsonqt::fieldObject(draft, "picks");
    const auto baseline = identities(before), live = identities(rows);
    const auto diff = computeQueuePlaylistDiff(baseline, live, {}, -1, -1, false, true);
    Array hunks = Array::array();
    QSet<int> recommended, defaults;
    for (const auto &h : diff.hunks) {
        const auto &item = h.liveIndex >= 0 ? rows[static_cast<size_t>(h.liveIndex)]
                                            : before[static_cast<size_t>(h.baseIndex)];
        const std::string kind = h.baseIndex < 0 ? "add" : h.liveIndex < 0 ? "remove" : "move";
        const bool recommendation = h.baseIndex < 0 && picks.contains(h.occurrenceId);
        if (recommendation) recommended.insert(h.id);
        else defaults.insert(h.id);
        hunks.push_back(Object{
            {"id", h.id}, {"kind", kind}, {"from", h.baseIndex}, {"to", h.liveIndex},
            {"title", jsonqt::fieldValue(item, "title")}, {"artist", jsonqt::fieldValue(item, "artist")},
            {"occurrence_id", h.occurrenceId},
            {"recommendation", recommendation}, {"selected", !recommendation},
        });
    }
    const int rename = int(hunks.size()) + 1;
    if (title != jsonqt::qstr(base, "title")) {
        defaults.insert(rename);
        hunks.push_back(Object{
            {"id", rename}, {"kind", "rename"}, {"title", jsonqt::jstr(title)},
            {"from", -1}, {"to", -1}, {"selected", true}, {"recommendation", false},
        });
    }
    const Array basis = linked
        ? Array::array({jsonqt::jstr(target), jsonqt::fieldValue(base, "revision"), jsonqt::fieldValue(current, "revision"),
                        jsonqt::jstr(title), linked, jsonqt::jstr(m_queueId),
                        jsonqt::jstr(QString::number(m_player.queueRevision())), idsOf(m_player.queue()), rows, before, hunks})
        : Array::array({jsonqt::jstr(target), jsonqt::fieldValue(base, "revision"), jsonqt::fieldValue(current, "revision"),
                        jsonqt::jstr(title), linked, rows, before, hunks});
    const std::string basisJson = muzaiten::native::dumpJson(basis);
    const auto token = QString::fromStdString(muzaiten::native::sha256Hex(basisJson));
    auto out = base;
    out["linked"] = linked;
    out["stale"] = outdated;
    out["diff_token"] = jsonqt::jstr(token);
    out["items"] = rows;
    out["count"] = static_cast<qint64>(rows.size());
    out["title"] = jsonqt::jstr(title);
    out["hunks"] = hunks;
    out["can_undo"] = draft.contains("undo");
    const auto latest = jsonqt::qstr(current, "latest_observation");
    const bool canFollow = !outdated && !linked && hunks.empty() && jsonqt::boolField(current, "local", false)
        && !jsonqt::boolField(current, "independent", false) && !latest.isEmpty();
    if (action == "read"_L1) {
        if (canFollow) {
            const auto source = store.read(target, latest);
            if (jsonqt::boolField(source, "complete", false) && !jsonqt::boolField(source, "recovery", false)
                && jsonqt::qstr(source, "collection_kind") == "finite"_L1) {
                out["follow_observation"] = jsonqt::jstr(latest);
                out["follow_title"] = jsonqt::fieldValue(source, "title");
                out["follow_count"] = jsonqt::fieldValue(source, "count");
            }
        }
        return out;
    }
    const bool directAddSupplied = action == "add"_L1
        && (jsonqt::hasField(args, "items") || jsonqt::hasField(args, "tracks") || jsonqt::hasField(args, "paths")
            || jsonqt::hasField(args, "track") || jsonqt::hasField(args, "path"));
    if ((!directAddSupplied || jsonqt::hasField(args, "diff_token")) && token != jsonqt::qstr(args, "diff_token"))
        return stale();
    if (action == "follow"_L1) {
        if (!canFollow || jsonqt::qstr(args, "observation") != latest) return stale();
        const auto saved = store.follow(target, jsonqt::qstr(current, "revision"), latest, &reason);
        if (saved.empty()) return error(reason, u"playlist-error"_s);
        playlistItemsChanged();
        if (!save(m_state, draftKey(target), Object::object())) return error(u"Playlist updated. Reload the draft."_s);
        return observedDiff(store, Object{{"id", jsonqt::jstr(target)}}, actor);
    }
    if (action == "detach"_L1 && linked) {
        if (!detachObservedQueue()) return error(u"Could not save the playlist draft"_s, u"playlist-error"_s);
        return Object{{"accepted", true}};
    }
    if (outdated && action != "reset"_L1 && action != "fork"_L1) return stale();

    std::unordered_set<int> selected;
    if (const Object *hunkIds = jsonqt::findField(args, "hunk_ids")) {
        if (!hunkIds->is_array()) return error(u"Expected an array of changes"_s);
        for (const auto &v : *hunkIds) {
            const int n = jsonqt::intVal(v, -1);
            if (!defaults.contains(n) && !recommended.contains(n)) return stale();
            selected.insert(n);
        }
    } else if (action == "fork"_L1) {
        for (int idVal : defaults) selected.insert(idVal);
    }
    if (jsonqt::boolField(args, "include_recommendations", false)) {
        for (int idVal : recommended) selected.insert(idVal);
    }
    if ((action == "apply"_L1 || action == "revert"_L1) && selected.empty())
        return error(u"Choose changes to review"_s);
    const auto prior = version(draft);
    bool project = linked;
    if (action == "apply"_L1 || action == "fork"_L1 || action == "preview"_L1) {
        auto result = materialize(applySelectedDiffHunks(baseline, live, diff, selected), before, rows);
        const auto resultTitle = selected.contains(rename) ? title : jsonqt::qstr(base, "title");
        if (action == "preview"_L1) {
            if (!jsonqt::boolField(base, "independent", false)) {
                for (const auto &row : result) {
                    if (jsonqt::hasField(row, "source_account")
                        && (jsonqt::fieldValue(row, "source_account") != jsonqt::fieldValue(base, "account")
                            || jsonqt::fieldValue(row, "source_extension") != jsonqt::fieldValue(base, "extension")))
                        return error(u"A selected row belongs to another account"_s, u"account-mismatch"_s);
                }
            }
            out["items"] = std::move(result);
            out["count"] = static_cast<qint64>(out["items"].size());
            out["title"] = jsonqt::jstr(resultTitle);
            return out;
        }
        if (action == "fork"_L1 && name.isEmpty()) return error(u"Name the copy"_s);
        const auto saved = action == "fork"_L1 ? store.fork(name, result, &reason)
            : store.commit(target, jsonqt::qstr(base, "revision"), result, &reason, resultTitle);
        if (saved.empty()) return error(reason, u"playlist-error"_s);
        playlistItemsChanged();
        if (action == "fork"_L1) return saved;
        rebind(draft, result, jsonqt::fieldArray(saved, "items"));
        draft["base"] = saved;
        draft.erase("undo");
        project = false;
    } else {
        const int index = jsonqt::intField(args, "index", -1);
        if (action == "revert"_L1) {
            rows = materialize(revertSelectedDiffHunks(baseline, live, diff, selected), before, rows);
            if (selected.contains(rename)) title = jsonqt::qstr(base, "title");
        } else if (action == "reset"_L1) {
            rows = jsonqt::fieldArray(current, "items");
            title = jsonqt::qstr(current, "title");
            draft["base"] = current;
        } else if (action == "undo"_L1 && draft.contains("undo")) {
            const auto previous = jsonqt::fieldObject(draft, "undo");
            rows = jsonqt::fieldArray(previous, "items");
            title = jsonqt::qstr(previous, "title");
        } else if (action == "rename"_L1 && !name.isEmpty()) {
            title = name;
            project = false;
        } else if (action == "remove"_L1 && index >= 0 && index < static_cast<int>(rows.size())) {
            rows.erase(rows.begin() + index);
        } else if (action == "move"_L1 && index >= 0 && index < static_cast<int>(rows.size())) {
            const int to = jsonqt::intField(args, "to", -1);
            if (to < 0 || to >= static_cast<int>(rows.size())) return error(u"Invalid destination"_s);
            auto row = std::move(rows[static_cast<size_t>(index)]);
            rows.erase(rows.begin() + index);
            rows.insert(rows.begin() + to, std::move(row));
        } else if (action == "add"_L1) {
            if (jsonqt::hasField(args, "queue_index")) {
                const auto rowId = mint();
                const int q = jsonqt::intField(args, "queue_index", -1);
                if (q < 0 || q >= static_cast<int>(m_player.queue().size())) return error(u"Invalid queue row"_s);
                auto track = m_player.queue().at(static_cast<size_t>(q));
                rows.push_back(fromTrack(track, rowId, m_serviceRouting ? m_serviceRouting().get() : nullptr));
                if (linked) {
                    track.queueOccurrenceId = mint().toStdString();
                    track.queueOccurrenceBody.clear();
                    auto tracks = jsonqt::fieldObject(draft, "tracks"), links = jsonqt::fieldObject(draft, "links");
                    tracks[jsonqt::jstr(rowId)] = snapshotTrackToJson(track, true, true);
                    links[track.queueOccurrenceId] = jsonqt::jstr(rowId);
                    draft["tracks"] = std::move(tracks);
                    draft["links"] = std::move(links);
                }
            } else if (directAddSupplied) {
                QVector<Track> supplied;
                const auto appendEntry = [&](const muzaiten::native::Json &val) -> bool {
                    Track t;
                    if (val.is_string()) {
                        t.path = jsonqt::qstrVal(val).toStdString();
                    } else if (val.is_object()) {
                        t.path = jsonqt::qstr(val, "path").toStdString();
                        t.title = jsonqt::qstr(val, "title").toStdString();
                        t.artistName = jsonqt::qstr(val, "artist").toStdString();
                        t.albumTitle = jsonqt::qstr(val, "album").toStdString();
                        if (val.contains("duration_ms")) {
                            t.durationMs = jsonqt::int64Field(val, "duration_ms", 0);
                        } else if (val.contains("duration_sec")) {
                            t.durationMs = static_cast<qint64>(jsonqt::doubleField(val, "duration_sec", 0.0) * 1000.0);
                        }
                        t.extensionConnectionId = jsonqt::qstr(val, "extension_connection_id").toStdString();
                        if (t.extensionConnectionId.empty())
                            t.extensionConnectionId = jsonqt::qstr(val, "connection_id").toStdString();
                        const std::string recId = jsonqt::qstr(val, "recording_id").toStdString();
                        if (!recId.empty()) {
                            t.localCatalogue.emplace();
                            t.localCatalogue->recording = recId;
                        }
                        t.extensionListingId = jsonqt::qstr(val, "listing_id").toStdString();
                        const std::string svc = jsonqt::qstr(val, "extension_service").toStdString();
                        const std::string key = jsonqt::qstr(val, "extension_key").toStdString();
                        if (!svc.empty() && !key.empty()) {
                            TrackListingIdentity lst;
                            lst.service = svc;
                            lst.key = key;
                            lst.ownerExtension = jsonqt::qstr(val, "extension_owner").toStdString();
                            lst.accountScoped = jsonqt::boolField(val, "extension_account_scoped", false);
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
                if (jsonqt::hasField(args, "items") || jsonqt::hasField(args, "tracks")) {
                    const std::string_view keyName = jsonqt::hasField(args, "items") ? "items" : "tracks";
                    const Object *arr = jsonqt::findField(args, keyName);
                    if (!arr || !arr->is_array()) return error(u"Invalid track list"_s);
                    for (const auto &v : *arr) {
                        if (!appendEntry(v)) return error(u"Invalid track entry"_s);
                    }
                } else if (const Object *pathsArr = jsonqt::findField(args, "paths")) {
                    if (!pathsArr->is_array()) return error(u"Invalid path list"_s);
                    for (const auto &v : *pathsArr) {
                        if (!appendEntry(v)) return error(u"Invalid track path"_s);
                    }
                } else if (const Object *trackVal = jsonqt::findField(args, "track")) {
                    if (!appendEntry(*trackVal)) return error(u"Invalid track entry"_s);
                } else if (const Object *pathVal = jsonqt::findField(args, "path")) {
                    if (!appendEntry(*pathVal)) return error(u"Invalid track path"_s);
                }
                if (supplied.isEmpty()) return error(u"No tracks supplied"_s);
                const auto routing = m_serviceRouting ? m_serviceRouting() : std::shared_ptr<const ServiceRoutingTable>{};
                auto tracks = jsonqt::fieldObject(draft, "tracks");
                auto links = jsonqt::fieldObject(draft, "links");
                for (Track &track : supplied) {
                    const auto rowId = mint();
                    rows.push_back(fromTrack(track, rowId, routing.get()));
                    if (linked) {
                        track.queueOccurrenceId = mint().toStdString();
                        track.queueOccurrenceBody.clear();
                        tracks[jsonqt::jstr(rowId)] = snapshotTrackToJson(track, true, true);
                        links[track.queueOccurrenceId] = jsonqt::jstr(rowId);
                    }
                }
                if (linked) {
                    draft["tracks"] = std::move(tracks);
                    draft["links"] = std::move(links);
                }
            } else {
                const auto rowId = mint();
                const auto source = store.read(jsonqt::qstr(args, "source_id"));
                const auto from = jsonqt::fieldArray(source, "items");
                if (index < 0 || index >= static_cast<int>(from.size())) return error(u"Invalid playlist row"_s);
                auto row = from[static_cast<size_t>(index)];
                if (!row.contains("source_account") && !jsonqt::qstr(source, "account").isEmpty()) {
                    row["source_account"] = jsonqt::fieldValue(source, "account");
                    row["source_extension"] = jsonqt::fieldValue(source, "extension");
                }
                row.erase("occurrence_key");
                row.erase("added_at_ms");
                row["occurrence_id"] = jsonqt::jstr(rowId);
                rows.push_back(std::move(row));
            }
        } else return error(u"Invalid draft operation or row"_s);
        draft["items"] = std::move(rows);
        draft["title"] = jsonqt::jstr(title);
        if (action == "undo"_L1 || outdated) draft.erase("undo");
        else draft["undo"] = prior;
    }
    if (linked) {
        m_observed = std::move(draft);
        if (project) projectObservedQueue(actor);
        scheduleQueueStateSave(true);
    } else if (!save(m_state, draftKey(target),
                     version(draft) == version(jsonqt::fieldObject(draft, "base")) && !draft.contains("undo")
                         ? Object::object() : draft)) {
        return error(u"Could not save playlist draft"_s, u"playlist-error"_s);
    }
    return observedDiff(store, Object{{"id", jsonqt::jstr(target)}}, actor);
}

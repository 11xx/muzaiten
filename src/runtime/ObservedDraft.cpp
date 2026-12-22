#include "runtime/QueueSession.h"

#include "db/SettingsStore.h"
#include "extensions/ServiceRouting.h"
#include "musicdata/CodecError.h"
#include "musicdata/TypeId.h"
#include "player/PlayerCore.h"
#include "runtime/ObservedPlaylists.h"
#include "runtime/ObservedPlayback.h"

#include "native/Crypto.h"
#include "native/Log.h"

#include <QJsonDocument>
#include <algorithm>
#include <span>

namespace {
using namespace Qt::StringLiterals;
using Object = QJsonObject;
using Array = QJsonArray;

QString oid(const QJsonValue &row) { return row.toObject()["occurrence_id"_L1].toString(); }
QString mint() { return QString::fromStdString(muzaiten::musicdata::TypeId::mint("occurrence").format()); }

Object error(const QString &message, const QString &code = u"invalid-request"_s)
{
    return {{"error"_L1, code}, {"code"_L1, code}, {"message"_L1, message}};
}

Object stale()
{
    return error(u"The queue or playlist changed. Reopen the diff, reset or save a copy."_s, u"stale-precondition"_s);
}

QString draftKey(const QString &id) { return u"observed.draft."_s + id; }

Object load(const SettingsStore &state, const QString &key)
{
    const auto bytes = state.setting(key).toLatin1();
    if (bytes.isEmpty()) return {};
    return QJsonDocument::fromJson(qUncompress(QByteArray::fromBase64(bytes))).object();
}

bool save(SettingsStore &state, const QString &key, const Object &value)
{
    if (value.isEmpty()) return state.removeSetting(key);
    const auto data = qCompress(QJsonDocument(value).toJson(QJsonDocument::Compact), 1);
    return !data.isEmpty() && state.setSetting(key, QString::fromLatin1(data.toBase64()));
}

Object cleanDraft(const Object &record)
{
    return {{"base"_L1, record}, {"items"_L1, record["items"_L1]}, {"title"_L1, record["title"_L1]}};
}

Object version(const Object &draft)
{
    return {{"items"_L1, draft["items"_L1]}, {"title"_L1, draft["title"_L1]}};
}

QString trackKey(const Track &track)
{
    if (track.extensionListing) return track.extensionListing->key;
    if (auto ref = MediaRef::fromUri(track.path)) return ref->item;
    if (track.localFile) return track.localFile->id;
    if (track.localCatalogue) return track.localCatalogue->recording;
    return track.queueOccurrenceId;
}

Object fromTrack(const Track &track, const QString &id, const ServiceRoutingTable *routing)
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    const auto ref = MediaRef::fromUri(track.path);
    const auto subject = ref && routing ? routing->derivePlaybackRefs(ref->extensionId, ref->item).subjectRef
                                       : EntityReference{ref ? ref->extensionId : u"local"_s, u"track"_s, trackKey(track)};
    const auto service = track.extensionListing ? track.extensionListing->service : subject.service;
    QString title = display.title.isEmpty() ? track.filename : display.title;
    if (title.isEmpty()) {
        if (ref) {
            title = ref->item;
        } else {
            const qsizetype slash = track.path.lastIndexOf(u'/');
            const QString fileName = slash >= 0 ? track.path.mid(slash + 1) : track.path;
            const qsizetype dot = fileName.lastIndexOf(u'.');
            title = dot >= 0 ? fileName.left(dot) : fileName;
        }
    }
    Object row{{"occurrence_id"_L1, id}, {"kind"_L1, "track"_L1},
            {"source"_L1, Object{{"service"_L1, service}, {"item"_L1, subject.item}, {"key"_L1, trackKey(track)}}},
            {"title"_L1, title},
            {"artist"_L1, display.artistName}, {"album"_L1, display.albumTitle},
            {"duration_ms"_L1, display.durationMs}};
    if (track.hasServiceSource()) {
        const auto extension = ref ? ref->extensionId
            : track.extensionListing ? track.extensionListing->ownerExtension : QString{};
        row.insert("source_extension"_L1, extension);
        row.insert("source_account"_L1, QString{});
        if (routing && !extension.isEmpty()) {
            const auto owner = ObservedPlayback::activeProvider(*routing, extension);
            const auto route = routing->routeTrack(track);
            const auto media = MediaRef::fromUri(route.uri);
            // Only a proven playback route can turn a live connection into a
            // durable account pin. Queue entries have no catalogue generation.
            if (owner && media && route.status == ServiceRouteResult::Status::Routed
                && route.extensionId == extension && media->extensionId == extension
                && route.connectionId == owner->activeConnectionId && media->item == trackKey(track)) {
                row.insert("source_account"_L1, owner->activeAccountId);
                row.insert("queue_source"_L1, true);
                row.insert("item"_L1, media->item);
            }
        }
    }
    return row;
}

QString itemKey(const Object &item)
{
    const auto listing = item["listing"_L1].toObject()["key"_L1].toString();
    return listing.isEmpty() ? item["source"_L1].toObject()["key"_L1].toString() : listing;
}

QVector<Track> identities(const Array &rows)
{
    QVector<Track> out;
    out.reserve(rows.size());
    for (const auto &row : rows) out.emplaceBack().queueOccurrenceId = oid(row);
    return out;
}

Array idsOf(std::span<const Track> tracks)
{
    Array out;
    for (const Track &track : tracks) out.append(track.queueOccurrenceId);
    return out;
}

Object indexed(const Array &items)
{
    Object out;
    for (const auto &v : items) out.insert(oid(v), v);
    return out;
}

Array materialize(const QVector<Track> &order, const Array &base, const Array &live)
{
    auto rows = indexed(base);
    for (const auto &row : live) rows.insert(oid(row), row);
    Array result;
    for (const auto &track : order) result.append(rows.value(track.queueOccurrenceId));
    return result;
}

// Local commits allocate permanent occurrence IDs for additions. Rebind by
// position in the exact submitted result, never by title or recording.
void rebind(Object &draft, const Array &submitted, const Array &saved)
{
    auto links = draft.value("links"_L1).toObject();
    auto tracks = draft.value("tracks"_L1).toObject();
    auto rows = draft.value("items"_L1).toArray();
    auto picks = draft.value("picks"_L1).toObject();
    QHash<QString, Object> changed;
    for (qsizetype i = 0; i < submitted.size(); ++i) {
        const auto before = oid(submitted[i]), after = oid(saved[i]);
        changed.insert(before, saved[i].toObject());
        if (before == after) continue;
        if (tracks.contains(before)) tracks.insert(after, tracks.take(before));
        if (picks.contains(before)) picks.insert(after, picks.take(before));
    }
    for (auto it = links.begin(); it != links.end(); ++it) {
        const auto replacement = changed.value(it.value().toString());
        if (!replacement.isEmpty()) it.value() = replacement["occurrence_id"_L1];
    }
    for (qsizetype i = 0; i < rows.size(); ++i) {
        const auto replacement = changed.value(oid(rows.at(i)));
        if (!replacement.isEmpty()) rows.replace(i, replacement);
    }
    draft.insert("items"_L1, rows);
    draft.insert("links"_L1, links);
    draft.insert("tracks"_L1, tracks);
    draft.insert("picks"_L1, picks);
}

// Only an exact extension of the observed prefix can advance a draft
// automatically. Missing occurrences in a short read are never deletions.
bool advancePrefix(Object &draft, const Object &current)
{
    const auto base = draft.value("base"_L1).toObject();
    if (base["revision"_L1] == current["revision"_L1]) return true;
    const auto previous = base["items"_L1].toArray(), next = current["items"_L1].toArray();
    if ((base["complete"_L1].toBool() && (!current["complete"_L1].toBool() || previous != next))
        || base["local"_L1].toBool() || next.size() < previous.size()
        || (!base["ordering"_L1].toString().isEmpty() && current["ordering"_L1] != base["ordering"_L1])
        || current["title"_L1] != base["title"_L1]
        || current["local"_L1].toBool() || base["account"_L1].toString().isEmpty()
        || current["account"_L1] != base["account"_L1] || current["extension"_L1] != base["extension"_L1]) return false;
    Array prefix;
    QSet<QString> prefixIds;
    for (qsizetype i = 0; i < previous.size(); ++i) {
        const auto old = previous[i].toObject(), row = next[i].toObject();
        if (oid(old) != oid(row) && (old["occurrence_key"_L1].toString().isEmpty()
            || old["occurrence_key"_L1] != row["occurrence_key"_L1] || itemKey(old) != itemKey(row))) return false;
        prefix.append(row);
        prefixIds.insert(oid(row));
    }
    rebind(draft, previous, prefix);
    auto rows = draft.value("items"_L1).toArray();
    qsizetype insertAt = rows.size();
    if (!prefixIds.isEmpty()) {
        for (qsizetype i = rows.size(); i-- > 0;) {
            if (prefixIds.contains(oid(rows.at(i)))) {
                insertAt = i + 1;
                break;
            }
        }
    }
    for (auto i = previous.size(); i < next.size(); ++i) rows.insert(insertAt++, next[i]);
    draft.insert("items"_L1, rows);
    draft.insert("base"_L1, current);
    draft.remove("undo"_L1);
    return true;
}
} // namespace

QString QueueSession::observedId() const
{
    return m_observed["base"_L1].toObject()["id"_L1].toString();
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
        emit autoplayRunChanged();
    }
}

void QueueSession::resetAutoplayRun()
{
    m_autoplayVia.clear();
    if (!m_autoplayRun.isEmpty()) {
        m_autoplayRun.clear();
        emit autoplayRunChanged();
    }
}

std::optional<muzaiten::domain::EntryProvenanceInput> QueueSession::entryProvenanceForTrack(const Track &track) const
{
    using muzaiten::domain::EntryProvenanceInput;
    if (!track.queueOccurrenceId.isEmpty() && m_generatedIds.contains(track.queueOccurrenceId)) {
        EntryProvenanceInput prov;
        prov.act = "listener";
        if (const auto it = m_generatedProvenance.constFind(track.queueOccurrenceId);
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
    if (track.queueOccurrenceId.isEmpty() || !m_generatedIds.contains(track.queueOccurrenceId))
        return std::nullopt;
    EntryProvenanceInput prov;
    prov.act = "generated";
    if (const auto it = m_generatedProvenance.constFind(track.queueOccurrenceId);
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
        if (runChanged) emit autoplayRunChanged();
    }
}

void QueueSession::linkObserved(const QJsonObject &record, const QStringList &occurrenceKeys,
                                const QVector<qsizetype> &sourceRows, bool exactOccurrences)
{
    const auto &queue = m_player.queue();
    const auto id = record["id"_L1].toString();
    if (id.isEmpty() || record["revision"_L1].toString().isEmpty() || queue.isEmpty()
        || queue.size() != occurrenceKeys.size()) return;
    auto draft = load(m_state, draftKey(id));
    if (draft.isEmpty()) draft = cleanDraft(record);
    else if (!advancePrefix(draft, record)) return;
    // Saved playback selects by draft occurrence and position. A catalogue
    // selection describes the service page and may include deleted rows or
    // precede a move. Keep that queue independent of a conflicting draft.
    const auto items = draft.value("items"_L1).toArray();
    if (!exactOccurrences && items != record["items"_L1].toArray()) return;
    Object links, tracks;
    QHash<QString, int> positions;
    QHash<QString, QList<int>> withoutKey;
    for (int i = 0; i < items.size(); ++i) {
        const auto item = items.at(i).toObject();
        const auto key = item["occurrence_key"_L1].toString();
        if (key.isEmpty()) withoutKey[itemKey(item)].append(i);
        else positions.insert(key, i);
    }
    QSet<QString> used;
    for (int i = 0; i < queue.size(); ++i) {
        const auto &track = queue[i];
        int pos = positions.value(occurrenceKeys[i], -1);
        if (exactOccurrences) {
            const auto source = sourceRows.value(i, -1);
            if (source < 0 || source >= items.size() || oid(items.at(source)) != occurrenceKeys[i]) return;
            pos = int(source);
        } else if (occurrenceKeys[i].isEmpty()) {
            auto &candidates = withoutKey[trackKey(track)];
            const auto source = sourceRows.value(i, -1);
            if (source >= 0 && source < items.size() && !record["local"_L1].toBool()
                && candidates.removeOne(int(source))) pos = int(source);
            else if (!candidates.isEmpty() && (candidates.size() == 1 || queue.size() == items.size()))
                pos = candidates.takeFirst();
        }
        if (pos < 0) return;
        const auto item = items.at(pos).toObject();
        const auto rowId = oid(item);
        if (rowId.isEmpty() || used.contains(rowId) || itemKey(item) != trackKey(track)) return;
        used.insert(rowId);
        links.insert(track.queueOccurrenceId, rowId);
        tracks.insert(rowId, snapshotTrackToJson(track, true, true));
    }
    ensureCurrentQueueIdentity();
    draft.insert("queue"_L1, m_queueId);
    draft.insert("links"_L1, links);
    draft.insert("tracks"_L1, tracks);
    draft.insert("order"_L1, idsOf(queue));
    m_observed = draft;
    saveObservedQueue();
    emit sourceChanged();
}

QString QueueSession::appendObservedPage(const ObservedPlaylists &store, const QString &id, const QString &revision,
                                         Object page, const QStringList &addedIds, const QVector<qsizetype> &sourceRows)
{
    const auto skip = [&] {
        if (hasObservedLink()) markDetours(addedIds);
        return QString{};
    };
    if (id.isEmpty() || revision.isEmpty() || page["kind"_L1] != "item"_L1
        || page["item"_L1].toObject()["kind"_L1] != "playlist"_L1 || page["collection_kind"_L1] != "finite"_L1
        || page["detail_dynamic"_L1].toBool() || !page["items"_L1].isArray()) return skip();

    // The cursor descends from the route's observation. The saved head can
    // instead be a longer read or a pinned local edit.
    const auto parent = store.read(id, revision);
    const auto session = page["session"_L1].toObject();
    const auto root = page["item"_L1].toObject()["source"_L1].toObject();
    const auto routing = m_serviceRouting ? m_serviceRouting() : nullptr;
    if (!routing || !ObservedPlayback::bindObservation(page, *routing)
        || parent.isEmpty() || parent["latest_observation"_L1] != revision
        || parent["local"_L1].toBool() || parent["complete"_L1].toBool() || parent["recovery"_L1].toBool()
        || parent["collection_kind"_L1] == "generated"_L1
        || parent["extension"_L1] != session["extension_id"_L1]
        || parent["account"_L1] != page["account_pin"_L1]
        || parent["connection_id"_L1] != session["connection_id"_L1]
        || parent["generation"_L1] != session["connection_generation"_L1]
        || parent["service"_L1] != root["service"_L1] || parent["key"_L1] != root["key"_L1]
        || parent["item"_L1].toObject()["source"_L1].toObject()["item"_L1] != root["item"_L1]
        || (!parent["ordering"_L1].toString().isEmpty() && parent["ordering"_L1] != page["ordering"_L1]))
        return skip();

    auto cumulative = parent["items"_L1].toArray();
    const auto offset = cumulative.size();
    for (const auto &row : page.value("items"_L1).toArray()) cumulative.append(row);
    page.insert("items"_L1, cumulative);
    page.insert("item"_L1, parent["item"_L1]);
    QString reason;
    const auto observation = store.observe(page, &reason, revision);
    if (observation.isEmpty()) {
        muzaiten::native::logWarnf("Could not save queue playlist observation: %s", qPrintable(reason));
        return skip();
    }
    const auto accepted = observation["revision"_L1].toString();
    const auto &queue = m_player.queue();
    qsizetype first = queue.size();
    if (!addedIds.isEmpty()) first = m_player.indexOfOccurrence(addedIds.first());
    if (observedId() == id && first >= 0 && first + addedIds.size() <= queue.size()
        && addedIds.size() == sourceRows.size()
        && idsOf(std::span(queue).subspan(first, addedIds.size())) == Array::fromStringList(addedIds)) {
        // Reconcile any pending user edits before extending the projection.
        syncObservedQueue(first, addedIds.size());
        const auto current = store.read(id);
        if (advancePrefix(m_observed, current)) {
            const auto items = observation["items"_L1].toArray();
            const auto known = indexed(current["items"_L1].toArray());
            auto links = m_observed.value("links"_L1).toObject();
            auto tracks = m_observed.value("tracks"_L1).toObject();
            for (qsizetype i = 0; i < addedIds.size(); ++i) {
                const auto &track = queue.at(first + i);
                const auto row = sourceRows.at(i);
                const auto key = row >= 0 && row < items.size() - offset ? oid(items.at(offset + row)) : QString{};
                if (!known.contains(key) || tracks.contains(key) || itemKey(known[key].toObject()) != trackKey(track)) {
                    markDetours({addedIds.at(i)});
                    continue;
                }
                links.insert(addedIds.at(i), key);
                tracks.insert(key, snapshotTrackToJson(track, true, true));
            }
            m_observed.insert("links"_L1, links);
            m_observed.insert("tracks"_L1, tracks);
            m_observed.insert("order"_L1, idsOf(queue));
            scheduleQueueStateSave();
        } else markDetours(addedIds);
    } else if (hasObservedLink()) markDetours(addedIds);
    emit playlistItemsChanged();
    return accepted;
}

// Keep non-playing rows in the draft. Only a previously projected occurrence
// can be removed by a native queue edit.
void QueueSession::syncObservedQueue(qsizetype skipStart, qsizetype skipCount)
{
    if (!hasObservedLink()) return;
    const auto &fullQueue = m_player.queue();
    QVector<Track> filtered;
    std::span<const Track> queue = fullQueue;
    if (skipCount > 0) {
        const qsizetype start = std::clamp(skipStart, qsizetype{0}, fullQueue.size());
        const qsizetype end = std::clamp(start + skipCount, start, fullQueue.size());
        filtered.reserve(fullQueue.size() - (end - start));
        for (qsizetype i = 0; i < start; ++i) filtered.append(fullQueue.at(i));
        for (qsizetype i = end; i < fullQueue.size(); ++i) filtered.append(fullQueue.at(i));
        queue = filtered;
    }
    const auto order = idsOf(queue);
    if (order == m_observed.value("order"_L1).toArray()) return;

    auto links = m_observed.value("links"_L1).toObject();
    auto tracks = m_observed.value("tracks"_L1).toObject();
    auto picks = m_observed.value("picks"_L1).toObject();
    auto rows = m_observed.value("items"_L1).toArray();
    auto byId = indexed(rows);
    const auto original = indexed(m_observed.value("base"_L1).toObject()["items"_L1].toArray());
    QSet<QString> projected, present;
    for (const auto &v : m_observed.value("order"_L1).toArray()) {
        const auto id = links.value(v.toString()).toString();
        if (!id.isEmpty()) projected.insert(id);
    }
    QList<QString> ordered;
    for (const auto &track : queue) {
        const auto &qid = track.queueOccurrenceId;
        auto id = links.value(qid).toString();
        if (id.isEmpty()) {
            if (m_ephemeralOccurrenceIds.contains(qid) && !m_generatedIds.contains(qid)) continue;
            id = mint();
            links.insert(qid, id);
            tracks.insert(id, snapshotTrackToJson(track, true, true));
            if (m_generatedIds.contains(qid)) picks.insert(id, true);
        }
        if (!byId.contains(id))
            byId.insert(id, original.contains(id) ? original.value(id) :
                QJsonValue(fromTrack(track, id, m_serviceRouting ? m_serviceRouting().get() : nullptr)));
        ordered.append(id);
        present.insert(id);
    }
    Array updated;
    qsizetype cursor = 0;
    for (const auto &row : std::as_const(rows)) {
        const auto id = oid(row);
        if (!projected.contains(id) && !present.contains(id)) {
            updated.append(row);
            continue;
        }
        if (!present.contains(id)) continue;
        while (cursor < ordered.size()) {
            const auto &next = ordered[cursor++];
            updated.append(byId.value(next));
            if (projected.contains(next)) break;
        }
    }
    while (cursor < ordered.size()) updated.append(byId.value(ordered[cursor++]));
    if (updated != rows) m_observed.insert("undo"_L1, version(m_observed));
    m_observed.insert("items"_L1, updated);
    m_observed.insert("links"_L1, links);
    m_observed.insert("tracks"_L1, tracks);
    m_observed.insert("picks"_L1, picks);
    m_observed.insert("order"_L1, order);
}

void QueueSession::saveObservedQueue()
{
    if (!hasObservedLink()) return;
    syncObservedQueue();
    if (m_observed == m_savedObserved) return;
    if (save(m_state, u"queue.observed"_s, m_observed)) m_savedObserved = m_observed;
    else emit failed(u"Could not save the linked queue draft"_s);
}

void QueueSession::restoreObservedQueue()
{
    const auto saved = load(m_state, u"queue.observed"_s);
    if (saved.isEmpty() || saved["queue"_L1].toString() != m_queueId) return;
    m_observed = m_savedObserved = saved;
    const auto links = saved["links"_L1].toObject(), picks = saved["picks"_L1].toObject();
    for (const auto &track : m_player.queue()) {
        if (picks.contains(links.value(track.queueOccurrenceId).toString()))
            m_generatedIds.insert(track.queueOccurrenceId);
    }
    if (saved["order"_L1].toArray() != idsOf(m_player.queue())) {
        // The settings mirror and queue store can reach disk independently.
        // Keep the review recoverable without interpreting a torn save as edits.
        m_observed.insert("order"_L1, idsOf(m_player.queue()));
        unlinkObservedQueue();
    }
}

void QueueSession::unlinkObservedQueue()
{
    // A changed queue identity or a torn restore cannot retain the link.
    if (!detachObservedQueue()) m_observed = m_savedObserved = {};
}

bool QueueSession::detachObservedQueue()
{
    if (!hasObservedLink()) return true;
    syncObservedQueue();
    auto draft = m_observed;
    draft.remove("queue"_L1);
    draft.remove("order"_L1);
    draft.remove("links"_L1);
    draft.remove("tracks"_L1);
    const auto key = draftKey(observedId());
    if (version(draft) == version(draft.value("base"_L1).toObject()) && !draft.contains("undo"_L1)) draft = {};
    if (!save(m_state, key, draft) || !m_state.removeSetting(u"queue.observed"_s)) {
        emit failed(u"Could not save the playlist draft"_s);
        return false;
    }
    m_observed = m_savedObserved = {};
    emit sourceChanged();
    return true;
}

void QueueSession::projectObservedQueue(const QString &actor)
{
    const auto links = m_observed.value("links"_L1).toObject();
    const auto tracks = m_observed.value("tracks"_L1).toObject();
    const auto current = m_player.queue();
    QHash<QString, int> positions;
    QVector<std::pair<int, Track>> detours;
    for (int i = 0; i < current.size(); ++i) {
        const auto id = links.value(current[i].queueOccurrenceId).toString();
        if (id.isEmpty()) detours.append({i, current[i]});
        else positions.insert(id, i);
    }
    QVector<Track> result;
    for (const auto &row : m_observed.value("items"_L1).toArray()) {
        const auto id = oid(row);
        if (positions.contains(id)) result.append(current[positions.value(id)]);
        else if (tracks.contains(id)) result.append(snapshotTrackFromJson(tracks.value(id).toObject()));
    }
    for (const auto &[index, track] : detours) result.insert(std::min(int(result.size()), index), track);
    if (idsOf(result) != idsOf(current))
        m_player.resetQueue(result, -1, -1, PlayerCore::QueueResetIntent::DerivedEdit, actor, true);
    m_observed.insert("order"_L1, idsOf(m_player.queue()));
}

QJsonObject QueueSession::observedDiff(const ObservedPlaylists &store, const Object &args, const QString &actor)
{
    const auto id = args["id"_L1].toString();
    const bool linked = hasObservedLink() && (id.isEmpty() || id == observedId());
    const auto target = linked ? observedId() : id;
    if (target.isEmpty()) return error(u"Queue is not linked to an observed playlist"_s, u"no-linked-playlist"_s);
    const auto action = args.value("action"_L1).toString(u"read"_s);
    const auto name = args["name"_L1].toString().trimmed();
    QString reason;
    const auto current = store.read(target, {}, &reason);
    if (current.isEmpty()) return error(reason.isEmpty() ? u"Playlist not found"_s : reason, u"not-found"_s);
    if (linked) syncObservedQueue();
    auto draft = linked ? m_observed : load(m_state, draftKey(target));
    if (draft.isEmpty()) draft = cleanDraft(current);
    const bool outdated = !advancePrefix(draft, current);
    const auto base = draft.value("base"_L1).toObject();
    const auto before = base["items"_L1].toArray();
    auto rows = draft.value("items"_L1).toArray();
    auto title = draft.value("title"_L1).toString();
    const auto picks = draft.value("picks"_L1).toObject();
    const auto baseline = identities(before), live = identities(rows);
    const auto diff = computeQueuePlaylistDiff(baseline, live, {}, -1, -1, false, true);
    Array hunks;
    QSet<int> recommended, defaults;
    for (const auto &h : diff.hunks) {
        const auto item = (h.liveIndex >= 0 ? rows.at(h.liveIndex) : before.at(h.baseIndex)).toObject();
        const auto kind = h.baseIndex < 0 ? "add"_L1 : h.liveIndex < 0 ? "remove"_L1 : "move"_L1;
        const bool recommendation = h.baseIndex < 0 && picks.contains(h.occurrenceId);
        if (recommendation) recommended.insert(h.id);
        else defaults.insert(h.id);
        hunks.append(Object{{"id"_L1, h.id}, {"kind"_L1, kind}, {"from"_L1, h.baseIndex}, {"to"_L1, h.liveIndex},
                            {"title"_L1, item["title"_L1]}, {"artist"_L1, item["artist"_L1]},
                            {"occurrence_id"_L1, h.occurrenceId},
                            {"recommendation"_L1, recommendation}, {"selected"_L1, !recommendation}});
    }
    const int rename = int(hunks.size()) + 1;
    if (title != base["title"_L1].toString()) {
        defaults.insert(rename);
        hunks.append(Object{{"id"_L1, rename}, {"kind"_L1, "rename"_L1}, {"title"_L1, title},
                            {"from"_L1, -1}, {"to"_L1, -1}, {"selected"_L1, true}, {"recommendation"_L1, false}});
    }
    const Array basis = linked
        ? Array{target, base["revision"_L1], current["revision"_L1], title, linked, m_queueId,
                QString::number(m_player.queueRevision()), idsOf(m_player.queue()), rows, before, hunks}
        : Array{target, base["revision"_L1], current["revision"_L1], title, linked, rows, before, hunks};
    const QByteArray basisJson = QJsonDocument(basis).toJson(QJsonDocument::Compact);
    const auto token = QString::fromStdString(muzaiten::native::sha256Hex(
        std::string_view(basisJson.constData(), static_cast<std::size_t>(basisJson.size()))));
    auto out = base;
    out.insert("linked"_L1, linked);
    out.insert("stale"_L1, outdated);
    out.insert("diff_token"_L1, token);
    out.insert("items"_L1, rows);
    out.insert("count"_L1, rows.size());
    out.insert("title"_L1, title);
    out.insert("hunks"_L1, hunks);
    out.insert("can_undo"_L1, draft.contains("undo"_L1));
    const auto latest = current["latest_observation"_L1].toString();
    const bool canFollow = !outdated && !linked && hunks.isEmpty() && current["local"_L1].toBool()
        && !current["independent"_L1].toBool() && !latest.isEmpty();
    if (action == "read"_L1) {
        if (canFollow) {
            const auto source = store.read(target, latest);
            if (source["complete"_L1].toBool() && !source["recovery"_L1].toBool()
                && source["collection_kind"_L1] == "finite"_L1) {
                out.insert("follow_observation"_L1, latest);
                out.insert("follow_title"_L1, source["title"_L1]);
                out.insert("follow_count"_L1, source["count"_L1]);
            }
        }
        return out;
    }
    const bool directAddSupplied = action == "add"_L1
        && (args.contains("items"_L1) || args.contains("tracks"_L1) || args.contains("paths"_L1)
            || args.contains("track"_L1) || args.contains("path"_L1));
    if ((!directAddSupplied || args.contains("diff_token"_L1)) && token != args["diff_token"_L1].toString())
        return stale();
    if (action == "follow"_L1) {
        if (!canFollow || args["observation"_L1] != latest) return stale();
        const auto saved = store.follow(target, current["revision"_L1].toString(), latest, &reason);
        if (saved.isEmpty()) return error(reason, u"playlist-error"_s);
        emit playlistItemsChanged();
        if (!save(m_state, draftKey(target), {})) return error(u"Playlist updated. Reload the draft."_s);
        return observedDiff(store, {{"id"_L1, target}}, actor);
    }
    if (action == "detach"_L1 && linked) {
        if (!detachObservedQueue()) return error(u"Could not save the playlist draft"_s, u"playlist-error"_s);
        return {{"accepted"_L1, true}};
    }
    if (outdated && action != "reset"_L1 && action != "fork"_L1) return stale();

    QSet<int> selected;
    if (args.contains("hunk_ids"_L1)) {
        if (!args["hunk_ids"_L1].isArray()) return error(u"Expected an array of changes"_s);
        for (const auto &v : args["hunk_ids"_L1].toArray()) {
            const int n = v.toInt(-1);
            if (!defaults.contains(n) && !recommended.contains(n)) return stale();
            selected.insert(n);
        }
    } else if (action == "fork"_L1) selected = defaults;
    if (args["include_recommendations"_L1].toBool()) selected.unite(recommended);
    if ((action == "apply"_L1 || action == "revert"_L1) && selected.isEmpty())
        return error(u"Choose changes to review"_s);
    const auto prior = version(draft);
    bool project = linked;
    if (action == "apply"_L1 || action == "fork"_L1 || action == "preview"_L1) {
        auto result = materialize(applySelectedDiffHunks(baseline, live, diff, selected), before, rows);
        const auto resultTitle = selected.contains(rename) ? title : base["title"_L1].toString();
        if (action == "preview"_L1) {
            if (!base["independent"_L1].toBool()) {
                for (const auto &v : std::as_const(result)) {
                    const auto row = v.toObject();
                    if (row.contains("source_account"_L1) && (row["source_account"_L1] != base["account"_L1]
                        || row["source_extension"_L1] != base["extension"_L1]))
                        return error(u"A selected row belongs to another account"_s, u"account-mismatch"_s);
                }
            }
            out.insert("items"_L1, result);
            out.insert("count"_L1, result.size());
            out.insert("title"_L1, resultTitle);
            return out;
        }
        if (action == "fork"_L1 && name.isEmpty()) return error(u"Name the copy"_s);
        const auto saved = action == "fork"_L1 ? store.fork(name, result, &reason)
            : store.commit(target, base["revision"_L1].toString(), result, &reason, resultTitle);
        if (saved.isEmpty()) return error(reason, u"playlist-error"_s);
        emit playlistItemsChanged();
        if (action == "fork"_L1) return saved;
        rebind(draft, result, saved["items"_L1].toArray());
        draft.insert("base"_L1, saved);
        draft.remove("undo"_L1);
        project = false;
    } else {
        const int index = args["index"_L1].toInt(-1);
        if (action == "revert"_L1) {
            rows = materialize(revertSelectedDiffHunks(baseline, live, diff, selected), before, rows);
            if (selected.contains(rename)) title = base["title"_L1].toString();
        } else if (action == "reset"_L1) {
            rows = current["items"_L1].toArray();
            title = current["title"_L1].toString();
            draft.insert("base"_L1, current);
        } else if (action == "undo"_L1 && draft.contains("undo"_L1)) {
            const auto previous = draft.value("undo"_L1).toObject();
            rows = previous["items"_L1].toArray();
            title = previous["title"_L1].toString();
        } else if (action == "rename"_L1 && !name.isEmpty()) {
            title = name;
            project = false;
        } else if (action == "remove"_L1 && index >= 0 && index < rows.size()) {
            rows.removeAt(index);
        } else if (action == "move"_L1 && index >= 0 && index < rows.size()) {
            const int to = args["to"_L1].toInt(-1);
            if (to < 0 || to >= rows.size()) return error(u"Invalid destination"_s);
            const auto row = rows.takeAt(index);
            rows.insert(to, row);
        } else if (action == "add"_L1) {
            if (args.contains("queue_index"_L1)) {
                const auto rowId = mint();
                const int q = args["queue_index"_L1].toInt(-1);
                if (q < 0 || q >= m_player.queue().size()) return error(u"Invalid queue row"_s);
                auto track = m_player.queue().at(q);
                rows.append(fromTrack(track, rowId, m_serviceRouting ? m_serviceRouting().get() : nullptr));
                if (linked) {
                    track.queueOccurrenceId = mint();
                    track.queueOccurrenceBody.clear();
                    auto tracks = draft.value("tracks"_L1).toObject(), links = draft.value("links"_L1).toObject();
                    tracks.insert(rowId, snapshotTrackToJson(track, true, true));
                    links.insert(track.queueOccurrenceId, rowId);
                    draft.insert("tracks"_L1, tracks);
                    draft.insert("links"_L1, links);
                }
            } else if (directAddSupplied) {
                QVector<Track> supplied;
                const auto appendEntry = [&](const QJsonValue &val) -> bool {
                    Track t;
                    if (val.isString()) {
                        t.path = val.toString();
                    } else if (val.isObject()) {
                        const auto obj = val.toObject();
                        t.path = obj.value("path"_L1).toString();
                        t.title = obj.value("title"_L1).toString();
                        t.artistName = obj.value("artist"_L1).toString();
                        t.albumTitle = obj.value("album"_L1).toString();
                        if (obj.contains("duration_ms"_L1)) {
                            t.durationMs = obj.value("duration_ms"_L1).toInteger(0);
                        } else if (obj.contains("duration_sec"_L1)) {
                            t.durationMs = static_cast<qint64>(obj.value("duration_sec"_L1).toDouble(0.0) * 1000.0);
                        }
                        t.extensionConnectionId = obj.value("extension_connection_id"_L1).toString();
                        if (t.extensionConnectionId.isEmpty())
                            t.extensionConnectionId = obj.value("connection_id"_L1).toString();
                        const QString recId = obj.value("recording_id"_L1).toString();
                        if (!recId.isEmpty()) {
                            t.localCatalogue.emplace();
                            t.localCatalogue->recording = recId;
                        }
                        t.extensionListingId = obj.value("listing_id"_L1).toString();
                        const QString svc = obj.value("extension_service"_L1).toString();
                        const QString key = obj.value("extension_key"_L1).toString();
                        if (!svc.isEmpty() && !key.isEmpty()) {
                            TrackListingIdentity lst;
                            lst.service = svc;
                            lst.key = key;
                            lst.ownerExtension = obj.value("extension_owner"_L1).toString();
                            lst.accountScoped = obj.value("extension_account_scoped"_L1).toBool(false);
                            t.extensionListing = std::move(lst);
                        }
                    } else {
                        return false;
                    }
                    if (t.path.isEmpty() || t.path.contains(QChar::Null)) return false;
                    if (isExtensionMedia(t.path) && !MediaRef::fromUri(t.path)) return false;
                    supplied.push_back(std::move(t));
                    return true;
                };
                if (args.contains("items"_L1) || args.contains("tracks"_L1)) {
                    const auto keyName = args.contains("items"_L1) ? "items"_L1 : "tracks"_L1;
                    if (!args[keyName].isArray()) return error(u"Invalid track list"_s);
                    for (const auto &v : args[keyName].toArray()) {
                        if (!appendEntry(v)) return error(u"Invalid track entry"_s);
                    }
                } else if (args.contains("paths"_L1)) {
                    if (!args["paths"_L1].isArray()) return error(u"Invalid path list"_s);
                    for (const auto &v : args["paths"_L1].toArray()) {
                        if (!appendEntry(v)) return error(u"Invalid track path"_s);
                    }
                } else if (args.contains("track"_L1)) {
                    if (!appendEntry(args["track"_L1])) return error(u"Invalid track entry"_s);
                } else if (args.contains("path"_L1)) {
                    if (!appendEntry(args["path"_L1])) return error(u"Invalid track path"_s);
                }
                if (supplied.isEmpty()) return error(u"No tracks supplied"_s);
                const auto routing = m_serviceRouting ? m_serviceRouting() : std::shared_ptr<const ServiceRoutingTable>{};
                auto tracks = draft.value("tracks"_L1).toObject();
                auto links = draft.value("links"_L1).toObject();
                for (Track &track : supplied) {
                    const auto rowId = mint();
                    rows.append(fromTrack(track, rowId, routing.get()));
                    if (linked) {
                        track.queueOccurrenceId = mint();
                        track.queueOccurrenceBody.clear();
                        tracks.insert(rowId, snapshotTrackToJson(track, true, true));
                        links.insert(track.queueOccurrenceId, rowId);
                    }
                }
                if (linked) {
                    draft.insert("tracks"_L1, tracks);
                    draft.insert("links"_L1, links);
                }
            } else {
                const auto rowId = mint();
                const auto source = store.read(args["source_id"_L1].toString());
                const auto from = source["items"_L1].toArray();
                if (index < 0 || index >= from.size()) return error(u"Invalid playlist row"_s);
                auto row = from[index].toObject();
                if (!row.contains("source_account"_L1) && !source["account"_L1].toString().isEmpty()) {
                    row.insert("source_account"_L1, source["account"_L1]);
                    row.insert("source_extension"_L1, source["extension"_L1]);
                }
                row.remove("occurrence_key"_L1);
                row.remove("added_at_ms"_L1);
                row.insert("occurrence_id"_L1, rowId);
                rows.append(row);
            }
        } else return error(u"Invalid draft operation or row"_s);
        draft.insert("items"_L1, rows);
        draft.insert("title"_L1, title);
        if (action == "undo"_L1 || outdated) draft.remove("undo"_L1);
        else draft.insert("undo"_L1, prior);
    }
    if (linked) {
        m_observed = draft;
        if (project) projectObservedQueue(actor);
        scheduleQueueStateSave(true);
    } else if (!save(m_state, draftKey(target),
                     version(draft) == version(draft.value("base"_L1).toObject()) && !draft.contains("undo"_L1)
                         ? Object{} : draft)) {
        return error(u"Could not save playlist draft"_s, u"playlist-error"_s);
    }
    return observedDiff(store, {{"id"_L1, target}}, actor);
}

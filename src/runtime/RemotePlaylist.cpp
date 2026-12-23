#include "runtime/RemotePlaylist.h"
#include "runtime/JsonQt.h"

#include <QHash>
#include <QSet>
#include <algorithm>

namespace RemotePlaylist {
using namespace Qt::StringLiterals;
using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

static Row rowOf(const ExtensionPlaylistItem &entry)
{
    return {entry.item, entry.occurrenceKey, QString::fromStdString(entry.track.title), entry.addedAtMs};
}

Json editableTargets(const ExtensionPlaylistList &list, const QString &only)
{
    Json result = Json::array();
    for (const auto &row : list.playlists) {
        if (row.editable && (only.isEmpty() || only == row.id))
            result.push_back(Json{{"id", jsonqt::jstr(row.id)}, {"title", jsonqt::jstr(row.title)}, {"track_count", row.itemCount}});
    }
    return result;
}

bool complete(const ExtensionPlaylistDetail &detail)
{
    if (!detail.complete || detail.collectionKind != u"finite" || !detail.nextCursor.isEmpty()
        || detail.playlistId.isEmpty() || detail.revision.isEmpty() || detail.title.isEmpty()
        || (detail.totalCount >= 0 && detail.totalCount != detail.items.size())) return false;
    QSet<QString> keys;
    for (const auto &entry : detail.items) {
        const auto &key = entry.occurrenceKey;
        if (entry.item.trimmed().isEmpty() || key.trimmed().isEmpty() || keys.contains(key)
            || key.startsWith(u"synthetic:"_s)) return false;
        keys.insert(key);
    }
    return true;
}

bool sameSnapshot(const ExtensionPlaylistDetail &before, const ExtensionPlaylistDetail &fresh)
{
    return complete(before) && complete(fresh) && before.editable && fresh.editable
        && before.playlistId == fresh.playlistId && before.title == fresh.title
        && before.revision == fresh.revision && before.ordering == fresh.ordering
        && before.availableOrderings == fresh.availableOrderings
        && std::ranges::equal(before.items, fresh.items, {}, rowOf, rowOf);
}

bool Plan::switchOnly() const { return mode == u"switch-manual"; }

bool Plan::isCreate() const { return mode == u"create"; }

bool Plan::confirmed(const Json &args) const
{
    return error.isEmpty() && !ops.isEmpty() && jsonqt::boolField(args, "confirmed", false)
        && (!readded || jsonqt::boolField(args, "confirm_readd", false));
}

static bool offersManual(const ExtensionPlaylistDetail &before)
{
    return before.ordering != u"manual" && before.availableOrderings.contains(u"manual"_s);
}

Json Plan::createPreview(int skipped) const
{
    QString summary;
    if (added == 0) summary = u"Create an empty playlist \"%1\" on the service."_s.arg(newTitle);
    else if (added == 1) summary = u"Create playlist \"%1\" with 1 track on the service."_s.arg(newTitle);
    else summary = u"Create playlist \"%1\" with %2 tracks on the service."_s.arg(newTitle).arg(added);
    QString warning;
    if (skipped == 1) warning = u"1 track is local or from another account and will be skipped."_s;
    else if (skipped > 1) warning = u"%1 tracks are local or from another account and will be skipped."_s.arg(skipped);
    Json items = Json::array();
    for (const auto &row : expected) {
        items.push_back(Json{{"item", jsonqt::jstr(row.item)}, {"title", jsonqt::jstr(row.title.isEmpty() ? row.item : row.title)}});
    }
    return Json{{"create", true}, {"remote_playlist", ""}, {"title", jsonqt::jstr(newTitle)},
            {"new_title", jsonqt::jstr(newTitle)}, {"description", jsonqt::jstr(description)},
            {"remote_revision", ""}, {"ordering", ""}, {"mode", "create"},
            {"added", added}, {"add_count", added}, {"moved", 0}, {"readded", 0},
            {"removed", 0}, {"skipped", skipped}, {"skipped_count", skipped},
            {"items", std::move(items)}, {"can_commit", !ops.isEmpty() && error.isEmpty()},
            {"can_sync", false}, {"can_readd", false}, {"can_switch_manual", false},
            {"can_manual", false}, {"summary", jsonqt::jstr(summary)}, {"warning", jsonqt::jstr(warning)},
            {"affected", Json::array()}, {"confirmation_required", false}};
}

Json Plan::preview(const ExtensionPlaylistDetail &before) const
{
    if (isCreate()) return createPreview();
    QString summary;
    QString warning;
    if (mode == u"selected") {
        if (removed == 1) summary = u"Remove one selected entry from the service."_s;
        else if (removed) summary = u"Remove %1 selected entries from the service."_s.arg(removed);
        if (!newTitle.isEmpty()) {
            if (!summary.isEmpty()) summary += u' ';
            summary += u"Rename the playlist to \"%1\"."_s.arg(newTitle);
        }
        if (removed)
            warning = u"A local copy preserves the original list. It cannot restore service entry dates or metadata."_s;
    } else if (mode == u"sync") {
        QStringList parts;
        if (added == 1) parts.append(u"add 1 track"_s);
        else if (added > 1) parts.append(u"add %1 tracks"_s.arg(added));
        if (removed == 1) parts.append(u"remove 1 track"_s);
        else if (removed > 1) parts.append(u"remove %1 tracks"_s.arg(removed));
        if (moved == 1) parts.append(u"move 1 track"_s);
        else if (moved > 1) parts.append(u"move %1 tracks"_s.arg(moved));
        if (!newTitle.isEmpty()) parts.append(u"rename to \"%1\""_s.arg(newTitle));
        if (parts.isEmpty()) {
            summary = partialSource
                ? u"No additions or rename to send. Removals require a complete local read."_s
                : before.ordering == u"top-voted"
                ? u"Vote order cannot predict the position of additions. Review a separate switch to Manual if available."_s
                : u"Playlist is already in sync with the service."_s;
        } else {
            summary = u"Sync changes: %1."_s.arg(parts.join(u", "_s));
        }
        QStringList warnings;
        if (removed)
            warnings.append(u"A local copy preserves the original list. It cannot restore service entry dates or metadata."_s);
        if (partialSource)
            warnings.append(u"Partial local read: removals are skipped until the full playlist is loaded."_s);
        warning = warnings.join(u' ');
    } else if (switchOnly()) {
        summary = u"Switch to Manual only. Review the revealed order before making further edits."_s;
    } else if (mode == u"manual") {
        summary = u"Move %1 existing entries in Manual order."_s.arg(moved);
    } else if (mode == u"add" && before.ordering == u"top-voted") {
        summary = u"Vote order cannot predict the position of additions. Review a separate switch to Manual if available."_s;
    } else if (mode == u"readd") {
        summary = u"Rebuild the newest entries. Add %1 new and re-add %2 existing tracks."_s.arg(added).arg(readded);
        if (readded)
            warning = u"Removing and re-adding these tracks resets their upstream addition dates and may lose entry metadata. "
                      "A local snapshot preserves the original list but cannot restore service dates, keys or metadata."_s;
    } else {
        summary = u"Add %1 missing tracks only. Keep existing entries and %2 ordering."_s.arg(added).arg(before.ordering);
        if (partialSource)
            warning = u"Partial local read: removals require a complete local read."_s;
    }
    return Json{{"remote_playlist", jsonqt::jstr(before.playlistId)}, {"title", jsonqt::jstr(before.title)},
            {"remote_revision", jsonqt::jstr(before.revision)}, {"ordering", jsonqt::jstr(before.ordering)},
            {"mode", jsonqt::jstr(mode)},
            {"added", added}, {"moved", moved}, {"readded", readded},
            {"removed", removed}, {"new_title", jsonqt::jstr(newTitle)}, {"partial_source", partialSource},
            {"can_commit", !ops.isEmpty() && error.isEmpty()}, {"can_sync", true},
            {"can_readd", before.ordering == u"newest-first"},
            {"can_switch_manual", offersManual(before)}, {"can_manual", before.ordering == u"manual"},
            {"summary", jsonqt::jstr(summary)}, {"warning", jsonqt::jstr(warning)}, {"affected", affected},
            {"confirmation_required", readded > 0}};
}

static bool editable(const ExtensionPlaylistDetail &before)
{
    return complete(before) && before.editable && (before.ordering == u"newest-first" || before.ordering == u"manual"
        || before.ordering == u"oldest-first" || before.ordering == u"top-voted");
}

static Plan refuse(const QString &error)
{
    Plan invalid;
    invalid.error = error;
    return invalid;
}

Plan planSelected(const ExtensionPlaylistDetail &before, const Json &basis,
                  const Json &projection, const Json &hunkIds)
{
    const auto mismatch = u"The complete saved playlist must match the service. Refresh and review again."_s;
    const auto invalid = u"Choose exact removals or a rename. Review additions and moves separately."_s;
    const Json *itemsPtr = jsonqt::findField(basis, "items");
    const Json *total = jsonqt::findField(basis, "total_count");
    if (!editable(before) || !jsonqt::boolField(basis, "complete", false) || jsonqt::boolField(basis, "independent", false)
        || jsonqt::qstr(basis, "collection_kind") != u"finite"_s || jsonqt::qstr(basis, "key") != before.playlistId
        || jsonqt::qstr(basis, "title") != before.title || jsonqt::qstr(basis, "ordering") != before.ordering
        || (jsonqt::hasField(basis, "provider_revision") && jsonqt::qstr(basis, "provider_revision") != before.revision)
        || !itemsPtr || !itemsPtr->is_array() || static_cast<qsizetype>(itemsPtr->size()) != before.items.size()
        || jsonqt::int64Field(basis, "count", -1) != static_cast<qint64>(itemsPtr->size())
        || (total && !total->is_null() && jsonqt::int64Val(*total, -1) != static_cast<qint64>(itemsPtr->size()))
        || jsonqt::qstr(basis, "revision").isEmpty() || jsonqt::qstr(basis, "service").isEmpty()
        || !jsonqt::boolField(projection, "complete", false) || jsonqt::boolField(projection, "stale", true))
        return refuse(mismatch);
    const Json &items = *itemsPtr;
    for (std::string_view field : {"id", "revision", "extension", "account", "generation",
                                   "service", "key", "ordering", "collection_kind"})
        if (jsonqt::fieldValue(basis, field) != jsonqt::fieldValue(projection, field)) return refuse(mismatch);

    // Only named removal hunks authorize deletion. The projection is an
    // independent check of the entire result, including unplayed entries.
    QSet<int> selected, removed;
    if (!hunkIds.is_array()) return refuse(invalid);
    for (const auto &v : hunkIds) {
        const int id = jsonqt::intVal(v, -1);
        if (id <= 0 || selected.contains(id)) return refuse(invalid);
        selected.insert(id);
    }
    if (selected.isEmpty()) return refuse(invalid);
    Plan result;
    result.mode = u"selected"_s;
    QSet<int> seen;
    for (const auto &h : jsonqt::fieldArray(projection, "hunks")) {
        if (!h.is_object()) continue;
        const int id = jsonqt::intField(h, "id", -1);
        if (!selected.contains(id)) continue;
        if (seen.contains(id) || jsonqt::boolField(h, "recommendation", false)) return refuse(invalid);
        seen.insert(id);
        const QString kind = jsonqt::qstr(h, "kind");
        if (kind == u"rename"_s) {
            const auto title = jsonqt::qstr(h, "title");
            if (!result.newTitle.isEmpty() || title.trimmed().isEmpty() || title == before.title
                || title.contains(QChar::Null)) return refuse(invalid);
            result.newTitle = title;
        } else if (kind == u"remove"_s) {
            const int index = jsonqt::intField(h, "from", -1);
            if (index < 0 || index >= static_cast<int>(items.size()) || removed.contains(index)
                || jsonqt::intField(h, "to", 0) != -1
                || jsonqt::fieldValue(h, "occurrence_id") != jsonqt::fieldValue(items[static_cast<size_t>(index)], "occurrence_id"))
                return refuse(invalid);
            removed.insert(index);
        } else return refuse(invalid);
    }
    if (seen != selected || jsonqt::qstr(projection, "title") != (result.newTitle.isEmpty() ? before.title : result.newTitle))
        return refuse(invalid);

    QSet<QString> ids;
    Json retained = Json::array();
    for (int i = 0; i < static_cast<int>(items.size()); ++i) {
        const auto &local = items[static_cast<size_t>(i)];
        const auto id = jsonqt::qstr(local, "occurrence_id");
        const auto ref = jsonqt::hasField(local, "listing") ? jsonqt::fieldObject(local, "listing") : jsonqt::fieldObject(local, "source");
        auto row = rowOf(before.items[i]);
        if (id.trimmed().isEmpty() || ids.contains(id)
            || jsonqt::fieldValue(ref, "service") != jsonqt::fieldValue(basis, "service")
            || (jsonqt::hasField(local, "source_extension") && jsonqt::fieldValue(local, "source_extension") != jsonqt::fieldValue(basis, "extension"))
            || (jsonqt::hasField(local, "source_account") && jsonqt::fieldValue(local, "source_account") != jsonqt::fieldValue(basis, "account"))
            || (jsonqt::hasField(local, "source_generation") && jsonqt::fieldValue(local, "source_generation") != jsonqt::fieldValue(basis, "generation"))
            || jsonqt::qstr(ref, "key") != row.item || jsonqt::qstr(local, "occurrence_key") != row.key) return refuse(mismatch);
        ids.insert(id);
        if (jsonqt::hasField(local, "added_at_ms")) {
            const auto date = jsonqt::int64Field(local, "added_at_ms", 0);
            if (date <= 0 || (row.addedAtMs && row.addedAtMs != date)) return refuse(mismatch);
            row.addedAtMs = date;
        }
        if (!removed.contains(i)) {
            retained.push_back(local);
            result.expected.append(row);
            continue;
        }
        auto &op = result.ops.emplaceBack();
        op.op = u"remove"_s;
        op.item = row.item;
        op.occurrenceKey = row.key;
        ++result.removed;
        Json affected = {{"item", jsonqt::jstr(row.item)},
                         {"title", jsonqt::jstr(row.title.isEmpty() ? row.item : row.title)},
                         {"position", i + 1}, {"occurrence_key", jsonqt::jstr(row.key)}};
        if (row.addedAtMs) affected["added_at_ms"] = *row.addedAtMs;
        result.affected.push_back(std::move(affected));
    }
    if (jsonqt::fieldArray(projection, "items") != retained
        || jsonqt::int64Field(projection, "count", -1) != static_cast<qint64>(retained.size()))
        return refuse(invalid);
    if (!result.newTitle.isEmpty()) {
        auto &op = result.ops.emplaceBack();
        op.op = u"rename"_s;
        op.title = result.newTitle;
    }
    return result;
}

Plan plan(const ExtensionPlaylistDetail &before, const QVector<Row> &desired, const QString &mode)
{
    Plan result;
    result.mode = mode;
    if (!editable(before))
        return refuse(u"Review needs a complete editable playlist with known ordering and exact entry identities."_s);
    if (result.switchOnly()) {
        if (!offersManual(before)) return refuse(u"The service does not offer a switch to Manual."_s);
        ExtensionPlaylistDiffOp op;
        op.op = u"set_ordering"_s;
        op.ordering = u"manual"_s;
        result.ops.append(op);
        return result;
    }
    const bool manual = mode == u"manual";
    const bool rebuild = mode == u"readd";
    if ((manual && before.ordering != u"manual") || (rebuild && before.ordering != u"newest-first")
        || (!manual && !rebuild && mode != u"add"))
        return refuse(u"That edit is unavailable in the current playlist order."_s);
    if (desired.isEmpty()) return refuse(u"No eligible tracks for this extension account."_s);

    QVector<Row> existing;
    QHash<QString, qsizetype> byItem, byKey;
    for (const auto &entry : before.items) {
        byKey.insert(entry.occurrenceKey, existing.size());
        byItem.insert(entry.item, byItem.contains(entry.item) ? -1 : existing.size());
        existing.append(rowOf(entry));
    }
    QVector<Row> target;
    QSet<QString> selectedKeys, newItems;
    for (const auto &row : desired) {
        if (row.item.trimmed().isEmpty()) return refuse(u"Missing service track identity."_s);
        const auto index = row.key.isEmpty() ? byItem.value(row.item, -2) : byKey.value(row.key, -1);
        if (index == -2) {
            if (newItems.contains(row.item)) return refuse(u"Cannot add duplicate tracks unambiguously."_s);
            newItems.insert(row.item);
            target.append(row);
        } else if (index < 0 || existing[index].item != row.item || selectedKeys.contains(existing[index].key)) {
            return refuse(u"Duplicate or changed playlist entries need exact matching identities."_s);
        } else {
            selectedKeys.insert(existing[index].key);
            target.append(existing[index]);
        }
    }
    auto add = [&](const Row &row) {
        ExtensionPlaylistDiffOp op;
        op.op = u"add"_s;
        op.item = row.item;
        result.ops.append(op);
        if (row.key.isEmpty()) ++result.added;
    };
    if (mode == u"add") {
        QVector<Row> additions;
        for (const auto &row : target) {
            if (!row.key.isEmpty()) continue;
            additions.append(row);
            add(row);
        }
        if (before.ordering == u"top-voted") {
            result.ops.clear();
            result.added = 0;
            result.expected = existing;
            return result;
        }
        result.expected = before.ordering == u"newest-first" ? additions + existing : existing + additions;
        return result;
    }

    // Unselected upstream entries survive in their original relative order.
    for (const auto &row : existing)
        if (!selectedKeys.contains(row.key)) target.append(row);
    result.expected = target;
    if (manual) {
        if (!newItems.isEmpty()) return refuse(u"Add missing tracks first, then review Manual moves."_s);
        for (qsizetype i = 0; i < target.size(); ++i) {
            if (target[i].key == existing[i].key) continue;
            const auto found = std::ranges::find(existing, target[i].key, &Row::key);
            ExtensionPlaylistDiffOp op;
            op.op = u"move_before"_s;
            op.occurrenceKey = target[i].key;
            op.beforeOccurrenceKey = existing[i].key;
            result.ops.append(op);
            existing.move(found - existing.begin(), i);
            ++result.moved;
        }
        return result;
    }

    // Removing a prefix's old occurrences leaves an ordered subsequence.
    // The longest such suffix gives the minimum number of head insertions.
    qsizetype head = target.size();
    for (auto it = existing.crbegin(); it != existing.crend() && head; ++it)
        if (it->key == target[head - 1].key) --head;
    for (qsizetype i = 0; i < head; ++i) {
        const auto &row = target[i];
        if (row.key.isEmpty()) continue;
        if (byItem.value(row.item) < 0) return refuse(u"Cannot re-add a duplicated track safely."_s);
        ExtensionPlaylistDiffOp op;
        op.op = u"remove"_s;
        op.item = row.item;
        op.occurrenceKey = row.key;
        result.ops.append(op);
        Json affected = {{"item", jsonqt::jstr(row.item)},
                         {"title", jsonqt::jstr(row.title.isEmpty() ? row.item : row.title)}};
        if (row.addedAtMs) affected["added_at_ms"] = *row.addedAtMs;
        result.affected.push_back(std::move(affected));
        result.expected[i].key.clear();
        ++result.readded;
    }
    for (qsizetype i = 0; i < head; ++i) add(target[i]);
    return result;
}

Plan planCreate(const QString &title, const QString &description, const QVector<Row> &desired)
{
    const QString trimmed = title.trimmed();
    if (trimmed.isEmpty() || trimmed.contains(QChar::Null))
        return refuse(u"Enter a playlist title."_s);
    if (description.contains(QChar::Null))
        return refuse(u"Invalid playlist description."_s);
    Plan result;
    result.mode = u"create"_s;
    result.newTitle = trimmed;
    result.description = description;
    ExtensionPlaylistDiffOp op;
    op.op = u"create"_s;
    op.title = trimmed;
    op.description = description;
    for (const auto &row : desired) {
        if (row.item.trimmed().isEmpty() || row.item.contains(QChar::Null))
            return refuse(u"Missing service track identity."_s);
        op.items.append(row.item);
        result.expected.append({row.item, {}, row.title, {}});
        ++result.added;
    }
    result.ops.append(std::move(op));
    return result;
}

Plan planSync(const ExtensionPlaylistDetail &before, const QVector<Row> &desired,
              const QString &desiredTitle, bool sourceComplete)
{
    if (!editable(before))
        return refuse(u"Review needs a complete editable playlist with known ordering and exact entry identities."_s);
    if (desiredTitle.contains(QChar::Null))
        return refuse(u"Invalid playlist title."_s);
    for (const auto &row : desired) {
        if (row.item.trimmed().isEmpty() || row.item.contains(QChar::Null))
            return refuse(u"Missing service track identity."_s);
    }

    Plan result;
    result.mode = u"sync"_s;
    result.partialSource = !sourceComplete;

    QVector<Row> existing;
    existing.reserve(before.items.size());
    QHash<QString, qsizetype> byKey;
    QHash<QString, QVector<qsizetype>> byItem;
    for (const auto &entry : before.items) {
        const qsizetype idx = existing.size();
        byKey.insert(entry.occurrenceKey, idx);
        byItem[entry.item].append(idx);
        existing.append(rowOf(entry));
    }

    QVector<qsizetype> matched(desired.size(), -1);
    QVector<bool> used(existing.size(), false);
    for (qsizetype i = 0; i < desired.size(); ++i) {
        if (desired[i].key.isEmpty()) continue;
        const qsizetype idx = byKey.value(desired[i].key, -1);
        if (idx >= 0 && !used[idx] && existing[idx].item == desired[i].item) {
            matched[i] = idx;
            used[idx] = true;
        }
    }
    for (qsizetype i = 0; i < desired.size(); ++i) {
        if (matched[i] >= 0) continue;
        const auto it = byItem.constFind(desired[i].item);
        if (it == byItem.cend()) continue;
        for (const qsizetype idx : *it) {
            if (!used[idx]) {
                matched[i] = idx;
                used[idx] = true;
                break;
            }
        }
    }

    // Never generate removals from an incomplete local read.
    QVector<Row> sim;
    sim.reserve(existing.size());
    for (qsizetype j = 0; j < existing.size(); ++j) {
        if (used[j] || !sourceComplete) {
            sim.append(existing[j]);
            continue;
        }
        auto &op = result.ops.emplaceBack();
        op.op = u"remove"_s;
        op.item = existing[j].item;
        op.occurrenceKey = existing[j].key;
        ++result.removed;
        Json affected = {{"item", jsonqt::jstr(existing[j].item)},
                         {"title", jsonqt::jstr(existing[j].title.isEmpty() ? existing[j].item : existing[j].title)},
                         {"position", static_cast<qint64>(j + 1)},
                         {"occurrence_key", jsonqt::jstr(existing[j].key)}};
        if (existing[j].addedAtMs) affected["added_at_ms"] = *existing[j].addedAtMs;
        result.affected.push_back(std::move(affected));
    }

    QVector<Row> desiredSurvivors;
    QVector<Row> additions;
    for (qsizetype i = 0; i < desired.size(); ++i) {
        if (matched[i] >= 0) desiredSurvivors.append(existing[matched[i]]);
        else additions.append({desired[i].item, {}, desired[i].title, {}});
    }
    if (!sourceComplete) {
        for (qsizetype j = 0; j < existing.size(); ++j) {
            if (!used[j]) desiredSurvivors.append(existing[j]);
        }
    }

    if (before.ordering == u"manual") {
        for (qsizetype i = 0; i < desiredSurvivors.size(); ++i) {
            if (desiredSurvivors[i].key == sim[i].key) continue;
            const auto found = std::ranges::find(sim, desiredSurvivors[i].key, &Row::key);
            if (found == sim.end()) continue;
            ExtensionPlaylistDiffOp op;
            op.op = u"move_before"_s;
            op.occurrenceKey = desiredSurvivors[i].key;
            op.beforeOccurrenceKey = sim[i].key;
            result.ops.append(std::move(op));
            sim.move(found - sim.begin(), i);
            ++result.moved;
        }
    }

    if (before.ordering == u"top-voted") {
        result.expected = sim;
    } else {
        for (const auto &row : additions) {
            ExtensionPlaylistDiffOp op;
            op.op = u"add"_s;
            op.item = row.item;
            result.ops.append(std::move(op));
            ++result.added;
        }
        result.expected = before.ordering == u"newest-first" ? additions + sim : sim + additions;
    }

    const QString trimmedTitle = desiredTitle.trimmed();
    if (!trimmedTitle.isEmpty() && trimmedTitle != before.title) {
        auto &op = result.ops.emplaceBack();
        op.op = u"rename"_s;
        op.title = trimmedTitle;
        result.newTitle = trimmedTitle;
    }
    return result;
}

bool matchesEffects(const ExtensionPlaylistDetail &before, const Plan &plan, const ExtensionPlaylistDetail &after)
{
    if (!complete(before) || !complete(after) || !plan.error.isEmpty() || plan.ops.isEmpty()
        || after.playlistId != before.playlistId || after.revision == before.revision
        || after.title != (plan.newTitle.isEmpty() ? before.title : plan.newTitle)
        || ((plan.mode == u"selected" || plan.mode == u"sync") && !after.editable)
        || after.ordering != (plan.switchOnly() ? u"manual"_s : before.ordering)) return false;
    QHash<QString, Row> original;
    for (const auto &row : before.items) original.insert(row.occurrenceKey, rowOf(row));
    if (plan.switchOnly()) {
        if (original.size() != after.items.size()) return false;
        for (const auto &row : after.items) {
            const auto prior = original.constFind(row.occurrenceKey);
            if (prior == original.cend() || prior->item != row.item
                || (prior->addedAtMs && row.addedAtMs && prior->addedAtMs != row.addedAtMs)) return false;
        }
        return true;
    }
    if (after.items.size() != plan.expected.size()) return false;
    for (qsizetype i = 0; i < plan.expected.size(); ++i) {
        const auto &row = after.items[i];
        const auto &expected = plan.expected[i];
        if (row.item != expected.item) return false;
        if (expected.key.isEmpty()) {
            if (original.contains(row.occurrenceKey)) return false;
        } else if (row.occurrenceKey != expected.key
                   || (plan.mode == u"selected" && original.value(expected.key).addedAtMs && !row.addedAtMs)
                   || (expected.addedAtMs && row.addedAtMs && expected.addedAtMs != row.addedAtMs)) return false;
    }
    return true;
}

bool verified(const ExtensionPlaylistDetail &before, const Plan &plan,
              const ExtensionPlaylistApplyResult &receipt, const ExtensionPlaylistDetail &after)
{
    if (receipt.playlistId != before.playlistId || after.revision != receipt.revision
        || !matchesEffects(before, plan, after)) return false;
    const bool all = receipt.occurrenceKeys.size() == after.items.size();
    if (plan.mode == u"selected" && !all) return false;
    if (!all && receipt.occurrenceKeys.size() != plan.added + plan.readded) return false;
    qsizetype index = 0;
    for (qsizetype i = 0; i < after.items.size(); ++i) {
        if (!all && (plan.switchOnly() || !plan.expected[i].key.isEmpty())) continue;
        const auto &row = after.items[i];
        if (index >= receipt.occurrenceKeys.size()
            || receipt.occurrenceKeys[index++] != qMakePair(row.item, row.occurrenceKey)) return false;
    }
    return index == receipt.occurrenceKeys.size();
}

bool verifiedCreate(const Plan &plan, const ExtensionPlaylistApplyResult &receipt,
                    const ExtensionPlaylistDetail &after)
{
    if (!plan.isCreate() || !plan.error.isEmpty() || plan.ops.isEmpty()
        || !complete(after) || !after.editable || receipt.playlistId.isEmpty()
        || after.playlistId != receipt.playlistId || after.revision != receipt.revision
        || after.title != plan.newTitle || after.items.size() != plan.expected.size())
        return false;
    for (qsizetype i = 0; i < plan.expected.size(); ++i) {
        if (after.items[i].item != plan.expected[i].item) return false;
    }
    if (receipt.occurrenceKeys.size() != after.items.size()) return false;
    for (qsizetype i = 0; i < after.items.size(); ++i) {
        const auto &row = after.items[i];
        if (receipt.occurrenceKeys[i] != qMakePair(row.item, row.occurrenceKey)) return false;
    }
    return true;
}

} // namespace RemotePlaylist

#include "runtime/RemotePlaylist.h"

#include "native/Json.h"
#include "native/Utf8.h"

#include <algorithm>
#include <cstddef>
#include <format>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace RemotePlaylist {
using muzaiten::native::Json;
namespace nj = muzaiten::native;

namespace {

Row rowOf(const ExtensionPlaylistItem &entry)
{
    return {entry.item, entry.occurrenceKey, entry.track.title, entry.addedAtMs};
}

bool offersManual(const ExtensionPlaylistDetail &before)
{
    return before.ordering != "manual"
        && std::ranges::find(before.availableOrderings, std::string_view("manual")) != before.availableOrderings.end();
}

bool editable(const ExtensionPlaylistDetail &before)
{
    return complete(before) && before.editable
        && (before.ordering == "newest-first" || before.ordering == "manual"
            || before.ordering == "oldest-first" || before.ordering == "top-voted");
}

Plan refuse(std::string error)
{
    Plan invalid;
    invalid.error = std::move(error);
    return invalid;
}

std::string joinStrings(const std::vector<std::string> &parts, std::string_view sep)
{
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out += sep;
        out += parts[i];
    }
    return out;
}

std::vector<Row> concatRows(const std::vector<Row> &a, const std::vector<Row> &b)
{
    std::vector<Row> out;
    out.reserve(a.size() + b.size());
    out.insert(out.end(), a.begin(), a.end());
    out.insert(out.end(), b.begin(), b.end());
    return out;
}

void moveRow(std::vector<Row> &vec, std::size_t from, std::size_t to)
{
    if (from == to) return;
    Row item = std::move(vec[from]);
    vec.erase(vec.begin() + static_cast<std::ptrdiff_t>(from));
    vec.insert(vec.begin() + static_cast<std::ptrdiff_t>(to), std::move(item));
}

} // namespace

Json editableTargets(const ExtensionPlaylistList &list, const std::string &only)
{
    Json result = Json::array();
    for (const auto &row : list.playlists) {
        if (row.editable && (only.empty() || only == row.id))
            result.push_back(Json{{"id", row.id}, {"title", row.title}, {"track_count", row.itemCount}});
    }
    return result;
}

bool complete(const ExtensionPlaylistDetail &detail)
{
    if (!detail.complete || detail.collectionKind != "finite" || !detail.nextCursor.empty()
        || detail.playlistId.empty() || detail.revision.empty() || detail.title.empty()
        || (detail.totalCount >= 0 && static_cast<std::size_t>(detail.totalCount) != detail.items.size())) return false;
    std::unordered_set<std::string> keys;
    for (const auto &entry : detail.items) {
        const auto &key = entry.occurrenceKey;
        if (nj::trimUnicode(entry.item).empty() || nj::trimUnicode(key).empty() || keys.contains(key)
            || key.starts_with("synthetic:")) return false;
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

bool Plan::switchOnly() const { return mode == "switch-manual"; }

bool Plan::isCreate() const { return mode == "create"; }

bool Plan::confirmed(const Json &args) const
{
    return error.empty() && !ops.empty() && nj::getBool(args, "confirmed", false)
        && (!readded || nj::getBool(args, "confirm_readd", false));
}

Json Plan::createPreview(int skipped) const
{
    std::string summary;
    if (added == 0) summary = std::format("Create an empty playlist \"{}\" on the service.", newTitle);
    else if (added == 1) summary = std::format("Create playlist \"{}\" with 1 track on the service.", newTitle);
    else summary = std::format("Create playlist \"{}\" with {} tracks on the service.", newTitle, added);
    std::string warning;
    if (skipped == 1) warning = "1 track is local or from another account and will be skipped.";
    else if (skipped > 1) warning = std::format("{} tracks are local or from another account and will be skipped.", skipped);
    Json items = Json::array();
    for (const auto &row : expected) {
        items.push_back(Json{{"item", row.item}, {"title", row.title.empty() ? row.item : row.title}});
    }
    return Json{{"create", true}, {"remote_playlist", ""}, {"title", newTitle},
            {"new_title", newTitle}, {"description", description},
            {"remote_revision", ""}, {"ordering", ""}, {"mode", "create"},
            {"added", added}, {"add_count", added}, {"moved", 0}, {"readded", 0},
            {"removed", 0}, {"skipped", skipped}, {"skipped_count", skipped},
            {"items", std::move(items)}, {"can_commit", !ops.empty() && error.empty()},
            {"can_sync", false}, {"can_readd", false}, {"can_switch_manual", false},
            {"can_manual", false}, {"summary", summary}, {"warning", warning},
            {"affected", Json::array()}, {"confirmation_required", false}};
}

Json Plan::preview(const ExtensionPlaylistDetail &before) const
{
    if (isCreate()) return createPreview();
    std::string summary;
    std::string warning;
    if (mode == "selected") {
        if (removed == 1) summary = "Remove one selected entry from the service.";
        else if (removed) summary = std::format("Remove {} selected entries from the service.", removed);
        if (!newTitle.empty()) {
            if (!summary.empty()) summary += ' ';
            summary += std::format("Rename the playlist to \"{}\".", newTitle);
        }
        if (removed)
            warning = "A local copy preserves the original list. It cannot restore service entry dates or metadata.";
    } else if (mode == "sync") {
        std::vector<std::string> parts;
        if (added == 1) parts.emplace_back("add 1 track");
        else if (added > 1) parts.push_back(std::format("add {} tracks", added));
        if (removed == 1) parts.emplace_back("remove 1 track");
        else if (removed > 1) parts.push_back(std::format("remove {} tracks", removed));
        if (moved == 1) parts.emplace_back("move 1 track");
        else if (moved > 1) parts.push_back(std::format("move {} tracks", moved));
        if (!newTitle.empty()) parts.push_back(std::format("rename to \"{}\"", newTitle));
        if (parts.empty()) {
            summary = partialSource
                ? "No additions or rename to send. Removals require a complete local read."
                : before.ordering == "top-voted"
                ? "Vote order cannot predict the position of additions. Review a separate switch to Manual if available."
                : "Playlist is already in sync with the service.";
        } else {
            summary = std::format("Sync changes: {}.", joinStrings(parts, ", "));
        }
        std::vector<std::string> warnings;
        if (removed)
            warnings.emplace_back("A local copy preserves the original list. It cannot restore service entry dates or metadata.");
        if (partialSource)
            warnings.emplace_back("Partial local read: removals are skipped until the full playlist is loaded.");
        warning = joinStrings(warnings, " ");
    } else if (switchOnly()) {
        summary = "Switch to Manual only. Review the revealed order before making further edits.";
    } else if (mode == "manual") {
        summary = std::format("Move {} existing entries in Manual order.", moved);
    } else if (mode == "add" && before.ordering == "top-voted") {
        summary = "Vote order cannot predict the position of additions. Review a separate switch to Manual if available.";
    } else if (mode == "readd") {
        summary = std::format("Rebuild the newest entries. Add {} new and re-add {} existing tracks.", added, readded);
        if (readded)
            warning = "Removing and re-adding these tracks resets their upstream addition dates and may lose entry metadata. "
                      "A local snapshot preserves the original list but cannot restore service dates, keys or metadata.";
    } else {
        summary = std::format("Add {} missing tracks only. Keep existing entries and {} ordering.", added, before.ordering);
        if (partialSource)
            warning = "Partial local read: removals require a complete local read.";
    }
    return Json{{"remote_playlist", before.playlistId}, {"title", before.title},
            {"remote_revision", before.revision}, {"ordering", before.ordering},
            {"mode", mode},
            {"added", added}, {"moved", moved}, {"readded", readded},
            {"removed", removed}, {"new_title", newTitle}, {"partial_source", partialSource},
            {"can_commit", !ops.empty() && error.empty()}, {"can_sync", true},
            {"can_readd", before.ordering == "newest-first"},
            {"can_switch_manual", offersManual(before)}, {"can_manual", before.ordering == "manual"},
            {"summary", summary}, {"warning", warning}, {"affected", affected},
            {"confirmation_required", readded > 0}};
}

Plan planSelected(const ExtensionPlaylistDetail &before, const Json &basis,
                  const Json &projection, const Json &hunkIds)
{
    const std::string mismatch = "The complete saved playlist must match the service. Refresh and review again.";
    const std::string invalid = "Choose exact removals or a rename. Review additions and moves separately.";
    const Json *itemsPtr = nj::findField(basis, "items");
    const Json *total = nj::findField(basis, "total_count");
    if (!editable(before) || !nj::getBool(basis, "complete", false) || nj::getBool(basis, "independent", false)
        || nj::getString(basis, "collection_kind") != "finite" || nj::getString(basis, "key") != before.playlistId
        || nj::getString(basis, "title") != before.title || nj::getString(basis, "ordering") != before.ordering
        || (nj::findField(basis, "provider_revision") != nullptr && nj::getString(basis, "provider_revision") != before.revision)
        || !itemsPtr || !itemsPtr->is_array() || itemsPtr->size() != before.items.size()
        || nj::getInt64(basis, "count", -1) != static_cast<std::int64_t>(itemsPtr->size())
        || (total && !total->is_null() && nj::getInt64(*total).value_or(-1) != static_cast<std::int64_t>(itemsPtr->size()))
        || nj::getString(basis, "revision").empty() || nj::getString(basis, "service").empty()
        || !nj::getBool(projection, "complete", false) || nj::getBool(projection, "stale", true))
        return refuse(mismatch);
    const Json &items = *itemsPtr;
    for (std::string_view field : {"id", "revision", "extension", "account", "generation",
                                   "service", "key", "ordering", "collection_kind"})
        if (nj::getValue(basis, field) != nj::getValue(projection, field)) return refuse(mismatch);

    // Only named removal hunks authorize deletion. The projection is an
    // independent check of the entire result, including unplayed entries.
    std::unordered_set<int> selected, removed;
    if (!hunkIds.is_array()) return refuse(invalid);
    for (const auto &v : hunkIds) {
        const int id = nj::getInt(v).value_or(-1);
        if (id <= 0 || selected.contains(id)) return refuse(invalid);
        selected.insert(id);
    }
    if (selected.empty()) return refuse(invalid);
    Plan result;
    result.mode = "selected";
    std::unordered_set<int> seen;
    for (const auto &h : nj::getArrayOrEmpty(projection, "hunks")) {
        if (!h.is_object()) continue;
        const int id = nj::getInt(h, "id", -1);
        if (!selected.contains(id)) continue;
        if (seen.contains(id) || nj::getBool(h, "recommendation", false)) return refuse(invalid);
        seen.insert(id);
        const std::string kind = nj::getString(h, "kind");
        if (kind == "rename") {
            const auto title = nj::getString(h, "title");
            if (!result.newTitle.empty() || nj::trimUnicode(title).empty() || title == before.title
                || title.find('\0') != std::string::npos) return refuse(invalid);
            result.newTitle = title;
        } else if (kind == "remove") {
            const int index = nj::getInt(h, "from", -1);
            if (index < 0 || index >= static_cast<int>(items.size()) || removed.contains(index)
                || nj::getInt(h, "to", 0) != -1
                || nj::getValue(h, "occurrence_id") != nj::getValue(items[static_cast<std::size_t>(index)], "occurrence_id"))
                return refuse(invalid);
            removed.insert(index);
        } else return refuse(invalid);
    }
    if (seen != selected || nj::getString(projection, "title") != (result.newTitle.empty() ? before.title : result.newTitle))
        return refuse(invalid);

    std::unordered_set<std::string> ids;
    Json retained = Json::array();
    for (int i = 0; i < static_cast<int>(items.size()); ++i) {
        const auto &local = items[static_cast<std::size_t>(i)];
        const auto id = nj::getString(local, "occurrence_id");
        const auto ref = nj::findField(local, "listing") != nullptr ? nj::getObjectOrEmpty(local, "listing") : nj::getObjectOrEmpty(local, "source");
        auto row = rowOf(before.items[static_cast<std::size_t>(i)]);
        if (nj::trimUnicode(id).empty() || ids.contains(id)
            || nj::getValue(ref, "service") != nj::getValue(basis, "service")
            || (nj::findField(local, "source_extension") != nullptr && nj::getValue(local, "source_extension") != nj::getValue(basis, "extension"))
            || (nj::findField(local, "source_account") != nullptr && nj::getValue(local, "source_account") != nj::getValue(basis, "account"))
            || (nj::findField(local, "source_generation") != nullptr && nj::getValue(local, "source_generation") != nj::getValue(basis, "generation"))
            || nj::getString(ref, "key") != row.item || nj::getString(local, "occurrence_key") != row.key) return refuse(mismatch);
        ids.insert(id);
        if (nj::findField(local, "added_at_ms") != nullptr) {
            const auto date = nj::getInt64(local, "added_at_ms", 0);
            if (date <= 0 || (row.addedAtMs && row.addedAtMs != date)) return refuse(mismatch);
            row.addedAtMs = date;
        }
        if (!removed.contains(i)) {
            retained.push_back(local);
            result.expected.push_back(row);
            continue;
        }
        auto &op = result.ops.emplace_back();
        op.op = "remove";
        op.item = row.item;
        op.occurrenceKey = row.key;
        ++result.removed;
        Json affected = {{"item", row.item},
                         {"title", row.title.empty() ? row.item : row.title},
                         {"position", i + 1}, {"occurrence_key", row.key}};
        if (row.addedAtMs) affected["added_at_ms"] = *row.addedAtMs;
        result.affected.push_back(std::move(affected));
    }
    if (nj::getArrayOrEmpty(projection, "items") != retained
        || nj::getInt64(projection, "count", -1) != static_cast<std::int64_t>(retained.size()))
        return refuse(invalid);
    if (!result.newTitle.empty()) {
        auto &op = result.ops.emplace_back();
        op.op = "rename";
        op.title = result.newTitle;
    }
    return result;
}

Plan plan(const ExtensionPlaylistDetail &before, const std::vector<Row> &desired, const std::string &mode)
{
    Plan result;
    result.mode = mode;
    if (!editable(before))
        return refuse("Review needs a complete editable playlist with known ordering and exact entry identities.");
    if (result.switchOnly()) {
        if (!offersManual(before)) return refuse("The service does not offer a switch to Manual.");
        ExtensionPlaylistDiffOp op;
        op.op = "set_ordering";
        op.ordering = "manual";
        result.ops.push_back(std::move(op));
        return result;
    }
    const bool manual = mode == "manual";
    const bool rebuild = mode == "readd";
    if ((manual && before.ordering != "manual") || (rebuild && before.ordering != "newest-first")
        || (!manual && !rebuild && mode != "add"))
        return refuse("That edit is unavailable in the current playlist order.");
    if (desired.empty()) return refuse("No eligible tracks for this extension account.");

    std::vector<Row> existing;
    std::unordered_map<std::string, std::ptrdiff_t> byItem, byKey;
    for (const auto &entry : before.items) {
        const auto idx = static_cast<std::ptrdiff_t>(existing.size());
        byKey[entry.occurrenceKey] = idx;
        byItem[entry.item] = byItem.contains(entry.item) ? -1 : idx;
        existing.push_back(rowOf(entry));
    }
    std::vector<Row> target;
    std::unordered_set<std::string> selectedKeys, newItems;
    for (const auto &row : desired) {
        if (nj::trimUnicode(row.item).empty()) return refuse("Missing service track identity.");
        std::ptrdiff_t index = -1;
        if (row.key.empty()) {
            const auto it = byItem.find(row.item);
            index = it != byItem.end() ? it->second : -2;
        } else {
            const auto it = byKey.find(row.key);
            index = it != byKey.end() ? it->second : -1;
        }
        if (index == -2) {
            if (newItems.contains(row.item)) return refuse("Cannot add duplicate tracks unambiguously.");
            newItems.insert(row.item);
            target.push_back(row);
        } else if (index < 0 || existing[static_cast<std::size_t>(index)].item != row.item
                   || selectedKeys.contains(existing[static_cast<std::size_t>(index)].key)) {
            return refuse("Duplicate or changed playlist entries need exact matching identities.");
        } else {
            const auto uIdx = static_cast<std::size_t>(index);
            selectedKeys.insert(existing[uIdx].key);
            target.push_back(existing[uIdx]);
        }
    }
    auto add = [&](const Row &row) {
        ExtensionPlaylistDiffOp op;
        op.op = "add";
        op.item = row.item;
        result.ops.push_back(std::move(op));
        if (row.key.empty()) ++result.added;
    };
    if (mode == "add") {
        std::vector<Row> additions;
        for (const auto &row : target) {
            if (!row.key.empty()) continue;
            additions.push_back(row);
            add(row);
        }
        if (before.ordering == "top-voted") {
            result.ops.clear();
            result.added = 0;
            result.expected = existing;
            return result;
        }
        result.expected = before.ordering == "newest-first" ? concatRows(additions, existing) : concatRows(existing, additions);
        return result;
    }

    // Unselected upstream entries survive in their original relative order.
    for (const auto &row : existing)
        if (!selectedKeys.contains(row.key)) target.push_back(row);
    result.expected = target;
    if (manual) {
        if (!newItems.empty()) return refuse("Add missing tracks first, then review Manual moves.");
        for (std::size_t i = 0; i < target.size(); ++i) {
            if (target[i].key == existing[i].key) continue;
            const auto found = std::ranges::find(existing, target[i].key, &Row::key);
            ExtensionPlaylistDiffOp op;
            op.op = "move_before";
            op.occurrenceKey = target[i].key;
            op.beforeOccurrenceKey = existing[i].key;
            result.ops.push_back(std::move(op));
            moveRow(existing, static_cast<std::size_t>(found - existing.begin()), i);
            ++result.moved;
        }
        return result;
    }

    // Removing a prefix's old occurrences leaves an ordered subsequence.
    // The longest such suffix gives the minimum number of head insertions.
    std::size_t head = target.size();
    for (auto it = existing.crbegin(); it != existing.crend() && head > 0; ++it)
        if (it->key == target[head - 1].key) --head;
    for (std::size_t i = 0; i < head; ++i) {
        const auto &row = target[i];
        if (row.key.empty()) continue;
        const auto itemIt = byItem.find(row.item);
        if (itemIt != byItem.end() && itemIt->second < 0) return refuse("Cannot re-add a duplicated track safely.");
        ExtensionPlaylistDiffOp op;
        op.op = "remove";
        op.item = row.item;
        op.occurrenceKey = row.key;
        result.ops.push_back(std::move(op));
        Json affected = {{"item", row.item},
                         {"title", row.title.empty() ? row.item : row.title}};
        if (row.addedAtMs) affected["added_at_ms"] = *row.addedAtMs;
        result.affected.push_back(std::move(affected));
        result.expected[i].key.clear();
        ++result.readded;
    }
    for (std::size_t i = 0; i < head; ++i) add(target[i]);
    return result;
}

Plan planCreate(const std::string &title, const std::string &description, const std::vector<Row> &desired)
{
    const std::string trimmed = nj::trimUnicode(title);
    if (trimmed.empty() || trimmed.find('\0') != std::string::npos)
        return refuse("Enter a playlist title.");
    if (description.find('\0') != std::string::npos)
        return refuse("Invalid playlist description.");
    Plan result;
    result.mode = "create";
    result.newTitle = trimmed;
    result.description = description;
    ExtensionPlaylistDiffOp op;
    op.op = "create";
    op.title = trimmed;
    op.description = description;
    for (const auto &row : desired) {
        if (nj::trimUnicode(row.item).empty() || row.item.find('\0') != std::string::npos)
            return refuse("Missing service track identity.");
        op.items.push_back(row.item);
        result.expected.push_back({row.item, {}, row.title, {}});
        ++result.added;
    }
    result.ops.push_back(std::move(op));
    return result;
}

Plan planSync(const ExtensionPlaylistDetail &before, const std::vector<Row> &desired,
              const std::string &desiredTitle, bool sourceComplete)
{
    if (!editable(before))
        return refuse("Review needs a complete editable playlist with known ordering and exact entry identities.");
    if (desiredTitle.find('\0') != std::string::npos)
        return refuse("Invalid playlist title.");
    for (const auto &row : desired) {
        if (nj::trimUnicode(row.item).empty() || row.item.find('\0') != std::string::npos)
            return refuse("Missing service track identity.");
    }

    Plan result;
    result.mode = "sync";
    result.partialSource = !sourceComplete;

    std::vector<Row> existing;
    existing.reserve(before.items.size());
    std::unordered_map<std::string, std::ptrdiff_t> byKey;
    std::unordered_map<std::string, std::vector<std::ptrdiff_t>> byItem;
    for (const auto &entry : before.items) {
        const auto idx = static_cast<std::ptrdiff_t>(existing.size());
        byKey[entry.occurrenceKey] = idx;
        byItem[entry.item].push_back(idx);
        existing.push_back(rowOf(entry));
    }

    std::vector<std::ptrdiff_t> matched(desired.size(), -1);
    std::vector<bool> used(existing.size(), false);
    for (std::size_t i = 0; i < desired.size(); ++i) {
        if (desired[i].key.empty()) continue;
        const auto it = byKey.find(desired[i].key);
        const std::ptrdiff_t idx = it != byKey.end() ? it->second : -1;
        if (idx >= 0 && !used[static_cast<std::size_t>(idx)]
            && existing[static_cast<std::size_t>(idx)].item == desired[i].item) {
            matched[i] = idx;
            used[static_cast<std::size_t>(idx)] = true;
        }
    }
    for (std::size_t i = 0; i < desired.size(); ++i) {
        if (matched[i] >= 0) continue;
        const auto it = byItem.find(desired[i].item);
        if (it == byItem.end()) continue;
        for (const std::ptrdiff_t idx : it->second) {
            if (!used[static_cast<std::size_t>(idx)]) {
                matched[i] = idx;
                used[static_cast<std::size_t>(idx)] = true;
                break;
            }
        }
    }

    // Never generate removals from an incomplete local read.
    std::vector<Row> sim;
    sim.reserve(existing.size());
    for (std::size_t j = 0; j < existing.size(); ++j) {
        if (used[j] || !sourceComplete) {
            sim.push_back(existing[j]);
            continue;
        }
        auto &op = result.ops.emplace_back();
        op.op = "remove";
        op.item = existing[j].item;
        op.occurrenceKey = existing[j].key;
        ++result.removed;
        Json affected = {{"item", existing[j].item},
                         {"title", existing[j].title.empty() ? existing[j].item : existing[j].title},
                         {"position", static_cast<std::int64_t>(j + 1)},
                         {"occurrence_key", existing[j].key}};
        if (existing[j].addedAtMs) affected["added_at_ms"] = *existing[j].addedAtMs;
        result.affected.push_back(std::move(affected));
    }

    std::vector<Row> desiredSurvivors;
    std::vector<Row> additions;
    for (std::size_t i = 0; i < desired.size(); ++i) {
        if (matched[i] >= 0) desiredSurvivors.push_back(existing[static_cast<std::size_t>(matched[i])]);
        else additions.push_back({desired[i].item, {}, desired[i].title, {}});
    }
    if (!sourceComplete) {
        for (std::size_t j = 0; j < existing.size(); ++j) {
            if (!used[j]) desiredSurvivors.push_back(existing[j]);
        }
    }

    if (before.ordering == "manual") {
        for (std::size_t i = 0; i < desiredSurvivors.size(); ++i) {
            if (desiredSurvivors[i].key == sim[i].key) continue;
            const auto found = std::ranges::find(sim, desiredSurvivors[i].key, &Row::key);
            if (found == sim.end()) continue;
            ExtensionPlaylistDiffOp op;
            op.op = "move_before";
            op.occurrenceKey = desiredSurvivors[i].key;
            op.beforeOccurrenceKey = sim[i].key;
            result.ops.push_back(std::move(op));
            moveRow(sim, static_cast<std::size_t>(found - sim.begin()), i);
            ++result.moved;
        }
    }

    if (before.ordering == "top-voted") {
        result.expected = sim;
    } else {
        for (const auto &row : additions) {
            ExtensionPlaylistDiffOp op;
            op.op = "add";
            op.item = row.item;
            result.ops.push_back(std::move(op));
            ++result.added;
        }
        result.expected = before.ordering == "newest-first" ? concatRows(additions, sim) : concatRows(sim, additions);
    }

    const std::string trimmedTitle = nj::trimUnicode(desiredTitle);
    if (!trimmedTitle.empty() && trimmedTitle != before.title) {
        auto &op = result.ops.emplace_back();
        op.op = "rename";
        op.title = trimmedTitle;
        result.newTitle = trimmedTitle;
    }
    return result;
}

bool matchesEffects(const ExtensionPlaylistDetail &before, const Plan &plan, const ExtensionPlaylistDetail &after)
{
    if (!complete(before) || !complete(after) || !plan.error.empty() || plan.ops.empty()
        || after.playlistId != before.playlistId || after.revision == before.revision
        || after.title != (plan.newTitle.empty() ? before.title : plan.newTitle)
        || ((plan.mode == "selected" || plan.mode == "sync") && !after.editable)
        || after.ordering != (plan.switchOnly() ? std::string("manual") : before.ordering)) return false;
    std::unordered_map<std::string, Row> original;
    for (const auto &row : before.items) original.emplace(row.occurrenceKey, rowOf(row));
    if (plan.switchOnly()) {
        if (original.size() != after.items.size()) return false;
        for (const auto &row : after.items) {
            const auto prior = original.find(row.occurrenceKey);
            if (prior == original.end() || prior->second.item != row.item
                || (prior->second.addedAtMs && row.addedAtMs && prior->second.addedAtMs != row.addedAtMs)) return false;
        }
        return true;
    }
    if (after.items.size() != plan.expected.size()) return false;
    for (std::size_t i = 0; i < plan.expected.size(); ++i) {
        const auto &row = after.items[i];
        const auto &expected = plan.expected[i];
        if (row.item != expected.item) return false;
        if (expected.key.empty()) {
            if (original.contains(row.occurrenceKey)) return false;
        } else {
            const auto origIt = original.find(expected.key);
            const bool origHasAddedAt = origIt != original.end() && origIt->second.addedAtMs.has_value();
            if (row.occurrenceKey != expected.key
                || (plan.mode == "selected" && origHasAddedAt && !row.addedAtMs)
                || (expected.addedAtMs && row.addedAtMs && expected.addedAtMs != row.addedAtMs)) return false;
        }
    }
    return true;
}

bool verified(const ExtensionPlaylistDetail &before, const Plan &plan,
              const ExtensionPlaylistApplyResult &receipt, const ExtensionPlaylistDetail &after)
{
    if (receipt.playlistId != before.playlistId || after.revision != receipt.revision
        || !matchesEffects(before, plan, after)) return false;
    const bool all = receipt.occurrenceKeys.size() == after.items.size();
    if (plan.mode == "selected" && !all) return false;
    if (!all && static_cast<int>(receipt.occurrenceKeys.size()) != plan.added + plan.readded) return false;
    std::size_t index = 0;
    for (std::size_t i = 0; i < after.items.size(); ++i) {
        if (!all && (plan.switchOnly() || !plan.expected[i].key.empty())) continue;
        const auto &row = after.items[i];
        if (index >= receipt.occurrenceKeys.size()
            || receipt.occurrenceKeys[index++] != std::pair<std::string, std::string>{row.item, row.occurrenceKey}) return false;
    }
    return index == receipt.occurrenceKeys.size();
}

bool verifiedCreate(const Plan &plan, const ExtensionPlaylistApplyResult &receipt,
                    const ExtensionPlaylistDetail &after)
{
    if (!plan.isCreate() || !plan.error.empty() || plan.ops.empty()
        || !complete(after) || !after.editable || receipt.playlistId.empty()
        || after.playlistId != receipt.playlistId || after.revision != receipt.revision
        || after.title != plan.newTitle || after.items.size() != plan.expected.size())
        return false;
    for (std::size_t i = 0; i < plan.expected.size(); ++i) {
        if (after.items[i].item != plan.expected[i].item) return false;
    }
    if (receipt.occurrenceKeys.size() != after.items.size()) return false;
    for (std::size_t i = 0; i < after.items.size(); ++i) {
        const auto &row = after.items[i];
        if (receipt.occurrenceKeys[i] != std::pair<std::string, std::string>{row.item, row.occurrenceKey}) return false;
    }
    return true;
}

} // namespace RemotePlaylist

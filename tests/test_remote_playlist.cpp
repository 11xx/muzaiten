#include "runtime/RemotePlaylist.h"
#include "native/Json.h"

#include <algorithm>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

using namespace RemotePlaylist;
using muzaiten::native::Json;

#define CHECK(expr) do { if (!(expr)) { std::cerr << "Failed " << __LINE__ << " " << #expr << '\n'; return 1; } } while (false)

namespace {
bool boolField(const Json &o, const char *k)
{
    return o.is_object() && o.contains(k) && o[k].is_boolean() && o[k].get<bool>();
}
int intField(const Json &o, const char *k)
{
    return (o.is_object() && o.contains(k) && o[k].is_number()) ? o[k].get<int>() : 0;
}
std::int64_t int64Field(const Json &o, const char *k)
{
    return (o.is_object() && o.contains(k) && o[k].is_number()) ? o[k].get<std::int64_t>() : 0;
}
std::string strField(const Json &o, const char *k)
{
    return (o.is_object() && o.contains(k) && o[k].is_string()) ? o[k].get<std::string>() : std::string{};
}
Json arrayField(const Json &o, const char *k)
{
    return (o.is_object() && o.contains(k) && o[k].is_array()) ? o[k] : Json::array();
}
} // namespace

static ExtensionPlaylistDetail snapshot(std::string_view ids, const std::string &order = "newest-first")
{
    ExtensionPlaylistDetail result;
    result.playlistId = "synthetic-list";
    result.title = "Offline fixture";
    result.revision = "read-1";
    result.editable = result.complete = true;
    result.collectionKind = "finite";
    result.ordering = order;
    result.availableOrderings = {"manual"};
    for (const char id : ids) {
        auto &row = result.items.emplace_back();
        row.item = std::string(1, id);
        row.occurrenceKey = "set-" + row.item;
        row.track.title = "Song " + row.item;
    }
    return result;
}

static std::vector<Row> desired(std::string_view ids)
{
    std::vector<Row> rows;
    for (const char id : ids) rows.push_back({std::string(1, id), {}, {}, {}});
    return rows;
}

static ExtensionPlaylistApplyResult receipt(const ExtensionPlaylistDetail &after)
{
    ExtensionPlaylistApplyResult result{after.playlistId, after.revision, {}};
    for (const auto &entry : after.items) result.occurrenceKeys.push_back({entry.item, entry.occurrenceKey});
    return result;
}

static int selectedEdits()
{
    auto before = snapshot("abc");
    before.items[1].item = "a";
    before.items[0].addedAtMs = 100;
    before.items[1].addedAtMs = 200;
    Json items = Json::array();
    for (const auto &entry : before.items) {
        Json row{{"occurrence_id", "local-" + entry.occurrenceKey},
                 {"occurrence_key", entry.occurrenceKey},
                 {"source", Json{{"service", "video"}, {"key", entry.item}}},
                 {"listing", Json{{"service", "music"}, {"key", entry.item}}}};
        if (!entry.addedAtMs) row["added_at_ms"] = 300;
        items.push_back(std::move(row));
    }
    const Json basis{{"id", "saved"}, {"revision", "local-1"}, {"key", before.playlistId},
                     {"extension", "provider"}, {"account", "owner"}, {"generation", 1}, {"service", "music"},
                     {"collection_kind", "finite"}, {"complete", true}, {"ordering", before.ordering},
                     {"title", before.title}, {"count", 3}, {"total_count", 3}, {"items", items}};
    const Json remove{{"id", 1}, {"kind", "remove"}, {"occurrence_id", "local-set-b"}, {"from", 1}, {"to", -1}};
    const Json rename{{"id", 4}, {"kind", "rename"}, {"title", "New"}};
    const Json hunks = Json::array({remove, Json{{"id", 2}, {"kind", "add"}},
                                    Json{{"id", 3}, {"kind", "move"}}, rename});
    auto preview = basis;
    preview["stale"] = false;
    preview["hunks"] = hunks;
    preview["title"] = "New";
    preview["count"] = 2;
    preview["items"] = Json::array({items.at(0), items.at(2)});
    const Json both = Json::array({1, 4});
    const auto p = planSelected(before, basis, preview, both);
    CHECK(p.error.empty() && p.ops.size() == 2 && p.removed == 1 && p.newTitle == "New");
    CHECK(p.ops[0].op == "remove" && p.ops[0].occurrenceKey == "set-b" && p.ops[0].item == "a");
    CHECK(p.ops[1].op == "rename" && strField(p.ops[1].toJson(), "title") == "New");
    CHECK(p.expected.size() == 2 && p.expected[0].key == "set-a" && p.expected[1].addedAtMs == 300);
    CHECK(intField(p.affected[0], "position") == 2 && int64Field(p.affected[0], "added_at_ms") == 200);
    CHECK(intField(p.preview(before), "removed") == 1 && strField(p.preview(before), "new_title") == "New");
    CHECK(!p.confirmed(Json::object()) && !p.confirmed(Json{{"confirmed", "true"}}) && p.confirmed(Json{{"confirmed", true}}));
    CHECK(!plan(before, desired("ac"), "selected").error.empty());
    CHECK(plan(before, {{"a", "set-a", {}, {}}}, "add").ops.empty());
    auto after = before;
    after.items.erase(after.items.begin() + 1);
    after.title = "New";
    after.revision = "read-2";
    CHECK(verified(before, p, receipt(after), after));
    auto ack = receipt(after);
    ack.occurrenceKeys.clear();
    CHECK(!verified(before, p, ack, after));
    auto wrong = after;
    wrong.title = before.title;
    CHECK(!verified(before, p, receipt(wrong), wrong));
    wrong = after;
    wrong.items[0].occurrenceKey = "set-b";
    CHECK(!verified(before, p, receipt(wrong), wrong));
    wrong = after;
    wrong.items[0].addedAtMs.reset();
    CHECK(!verified(before, p, receipt(wrong), wrong));
    wrong = after;
    wrong.items[1].addedAtMs = 301;
    CHECK(!verified(before, p, receipt(wrong), wrong));
    wrong = after;
    std::swap(wrong.items[0], wrong.items[1]);
    CHECK(!verified(before, p, receipt(wrong), wrong));
    wrong = after;
    wrong.complete = false;
    CHECK(!verified(before, p, receipt(wrong), wrong));
    auto single = preview;
    single["title"] = before.title;
    const auto removal = planSelected(before, basis, single, Json::array({1}));
    CHECK(removal.ops.size() == 1 && removal.newTitle.empty());
    single = preview;
    single["items"] = items;
    single["count"] = 3;
    const auto titleOnly = planSelected(before, basis, single, Json::array({4}));
    CHECK(titleOnly.ops.size() == 1 && titleOnly.removed == 0 && titleOnly.expected.size() == 3);
    CHECK(!planSelected(before, basis, preview, Json::array({4})).error.empty());
    CHECK(!planSelected(before, basis, preview, Json::array({1})).error.empty());
    CHECK(!planSelected(before, basis, preview, Json::array()).error.empty());
    CHECK(!planSelected(before, basis, preview, Json::array({1, 1, 4})).error.empty());
    CHECK(!planSelected(before, basis, preview, Json::array({1, 2, 4})).error.empty());
    CHECK(!planSelected(before, basis, preview, Json::array({1, 3, 4})).error.empty());
    auto bad = preview;
    auto forged = remove;
    forged["occurrence_id"] = "local-set-a";
    bad["hunks"] = Json::array({forged, rename});
    CHECK(!planSelected(before, basis, bad, both).error.empty());
    bad = preview;
    bad["generation"] = 2;
    CHECK(!planSelected(before, basis, bad, both).error.empty());
    bad = basis;
    bad["complete"] = false;
    CHECK(!planSelected(before, bad, preview, both).error.empty());
    bad = basis;
    bad["total_count"] = 4;
    CHECK(!planSelected(before, bad, preview, both).error.empty());
    auto foreign = items.at(1);
    foreign["source_account"] = "other";
    bad = basis;
    bad["items"] = Json::array({items.at(0), foreign, items.at(2)});
    CHECK(!planSelected(before, bad, preview, both).error.empty());
    for (int i = 0; i < 6; ++i) {
        auto drift = before;
        if (i == 0) drift.title = "Unexpected";
        if (i == 1) drift.items[1].occurrenceKey = "other";
        if (i == 2) drift.items[1].item = "other";
        if (i == 3) drift.items.pop_back();
        if (i == 4) drift.editable = false;
        if (i == 5) drift.ordering = "manual";
        CHECK(!planSelected(drift, basis, preview, both).error.empty());
    }
    Json removals = Json::array();
    for (size_t i = 0; i < items.size(); ++i)
        removals.push_back(Json{{"id", static_cast<int>(i + 1)}, {"kind", "remove"}, {"from", static_cast<int>(i)}, {"to", -1},
                                {"occurrence_id", items.at(i).at("occurrence_id")}});
    auto empty = preview;
    empty["hunks"] = removals;
    empty["title"] = before.title;
    empty["items"] = Json::array();
    empty["count"] = 0;
    CHECK(!planSelected(before, basis, empty, Json::array({1, 2})).error.empty());
    const auto clear = planSelected(before, basis, empty, Json::array({1, 2, 3}));
    CHECK(clear.removed == 3 && clear.ops.size() == 3 && clear.expected.empty());
    after.items.clear();
    after.title = before.title;
    CHECK(verified(before, clear, receipt(after), after));
    return 0;
}

static int createAndSyncPlans()
{
    // 1. mode: "create" planning, preview, and verification.
    CHECK(!planCreate("   ", {}, {}).error.empty());
    CHECK(!planCreate(std::string("Bad\0Name", 8), {}, {}).error.empty());
    CHECK(!planCreate("Ok", std::string("Bad\0Desc", 8), {}).error.empty());
    CHECK(!planCreate("Ok", {}, {{" ", {}, {}, {}}}).error.empty());

    const auto emptyCreate = planCreate("  Fresh Empty  ", "Notes", {});
    CHECK(emptyCreate.error.empty() && emptyCreate.isCreate() && emptyCreate.newTitle == "Fresh Empty");
    CHECK(emptyCreate.added == 0 && emptyCreate.ops.size() == 1 && emptyCreate.ops[0].op == "create");
    CHECK(emptyCreate.ops[0].title == "Fresh Empty" && emptyCreate.ops[0].description == "Notes"
          && emptyCreate.ops[0].items.empty());
    CHECK(!emptyCreate.confirmed(Json::object()) && emptyCreate.confirmed(Json{{"confirmed", true}}));
    const auto emptyPreview = emptyCreate.createPreview(2);
    CHECK(boolField(emptyPreview, "create") && intField(emptyPreview, "add_count") == 0
          && intField(emptyPreview, "skipped_count") == 2 && boolField(emptyPreview, "can_commit"));
    auto createdEmpty = snapshot("", "manual");
    createdEmpty.playlistId = "new-1";
    createdEmpty.title = "Fresh Empty";
    createdEmpty.revision = "r-1";
    CHECK(verifiedCreate(emptyCreate, receipt(createdEmpty), createdEmpty));

    const auto filledCreate = planCreate("Road Trip", {}, desired("xyz"));
    CHECK(filledCreate.error.empty() && filledCreate.added == 3 && filledCreate.ops.size() == 1);
    CHECK(filledCreate.ops[0].items == (std::vector<std::string>{"x", "y", "z"}));
    const auto filledPreview = filledCreate.createPreview(1);
    CHECK(arrayField(filledPreview, "items").size() == 3 && intField(filledPreview, "skipped") == 1);
    auto createdFilled = snapshot("xyz", "manual");
    createdFilled.playlistId = "new-2";
    createdFilled.title = "Road Trip";
    createdFilled.revision = "r-2";
    CHECK(verifiedCreate(filledCreate, receipt(createdFilled), createdFilled));
    auto wrongTitle = createdFilled;
    wrongTitle.title = "Other";
    CHECK(!verifiedCreate(filledCreate, receipt(wrongTitle), wrongTitle));
    auto wrongOrder = createdFilled;
    std::swap(wrongOrder.items[0], wrongOrder.items[1]);
    CHECK(!verifiedCreate(filledCreate, receipt(wrongOrder), wrongOrder));

    // 2. Unified mode: "sync" in manual ordering: remove + move + add + rename in one plan.
    auto live = snapshot("abcd", "manual");
    live.items[1].addedAtMs = 555;
    std::vector<Row> target{
        {"c", "set-c", "Song c", {}},
        {"a", "set-a", "Song a", {}},
        {"d", "set-d", "Song d", {}},
        {"x", {}, "Song x", {}},
    };
    const auto synced = planSync(live, target, "Renamed Mix", /*sourceComplete=*/true);
    CHECK(synced.error.empty() && synced.mode == "sync");
    CHECK(synced.removed == 1 && synced.moved == 1 && synced.added == 1 && synced.newTitle == "Renamed Mix");
    CHECK(synced.ops.size() == 4);
    CHECK(synced.ops[0].op == "remove" && synced.ops[0].occurrenceKey == "set-b");
    CHECK(synced.ops[1].op == "move_before" && synced.ops[1].occurrenceKey == "set-c"
          && synced.ops[1].beforeOccurrenceKey == "set-a");
    CHECK(synced.ops[2].op == "add" && synced.ops[2].item == "x");
    CHECK(synced.ops[3].op == "rename" && synced.ops[3].title == "Renamed Mix");
    CHECK(synced.affected.size() == 1 && intField(synced.affected[0], "position") == 2
          && int64Field(synced.affected[0], "added_at_ms") == 555);
    const auto syncPreview = synced.preview(live);
    CHECK(boolField(syncPreview, "can_commit") && !boolField(syncPreview, "partial_source"));
    CHECK(strField(syncPreview, "new_title") == "Renamed Mix"
          && !strField(syncPreview, "warning").empty());
    auto afterSync = snapshot("cadx", "manual");
    afterSync.title = "Renamed Mix";
    afterSync.revision = "read-2";
    afterSync.items[3].occurrenceKey = "set-x-new";
    CHECK(verified(live, synced, receipt(afterSync), afterSync));

    // Duplicate-safe removal by occurrence_key in sync mode.
    auto dupLive = snapshot("abc", "manual");
    dupLive.items[1].item = "a"; // [a(set-a), a(set-b), c(set-c)]
    const auto dupSync = planSync(dupLive, {{"a", "set-b", {}, {}}, {"c", "set-c", {}, {}}},
                                  dupLive.title, true);
    CHECK(dupSync.error.empty() && dupSync.removed == 1 && dupSync.ops.size() == 1);
    CHECK(dupSync.ops[0].op == "remove" && dupSync.ops[0].occurrenceKey == "set-a");

    // Newest-first sync removes deleted tracks, adds new tracks at head, and renames without re-add.
    auto newest = snapshot("abc", "newest-first");
    const auto newestSync = planSync(newest, desired("xac"), "Updated", true);
    CHECK(newestSync.error.empty() && newestSync.removed == 1 && newestSync.added == 1
          && newestSync.readded == 0 && newestSync.newTitle == "Updated");
    auto afterNewest = snapshot("xac", "newest-first");
    afterNewest.title = "Updated";
    afterNewest.revision = "read-3";
    afterNewest.items[0].occurrenceKey = "set-x-new";
    CHECK(verified(newest, newestSync, receipt(afterNewest), afterNewest));

    // Partial-source safety: NEVER generate removals when sourceComplete is false!
    const auto partialSync = planSync(live, desired("ax"), live.title, /*sourceComplete=*/false);
    CHECK(partialSync.error.empty() && partialSync.partialSource);
    CHECK(partialSync.removed == 0 && partialSync.added == 1);
    CHECK(partialSync.expected.size() == 5);
    CHECK(boolField(partialSync.preview(live), "partial_source"));
    CHECK(!strField(partialSync.preview(live), "warning").empty());

    // Already in sync produces empty ops and can_commit == false.
    const auto noopSync = planSync(live, desired("abcd"), live.title, true);
    CHECK(noopSync.error.empty() && noopSync.ops.empty() && !boolField(noopSync.preview(live), "can_commit"));

    return 0;
}

int main()
{
    CHECK(selectedEdits() == 0);
    CHECK(createAndSyncPlans() == 0);
    ExtensionPlaylistList list;
    list.playlists.push_back({"id", "Editable", {}, -1, true});
    list.playlists.push_back({"locked", "Locked", "r1", 4, false});
    CHECK(editableTargets(list).size() == 1);
    CHECK(strField(editableTargets(list).front(), "id") == "id");
    CHECK(editableTargets(list, "locked").empty());

    auto before = snapshot("abcd");
    before.items[2].addedAtMs = 123;
    const auto queue = desired("xcabd");
    auto additions = plan(before, queue, "add");
    CHECK(additions.ops.size() == 1 && additions.ops.front().item == "x");
    CHECK(additions.expected.front().item == "x" && additions.expected.at(1).item == "a");
    CHECK(!additions.confirmed(Json::object()));
    auto after = snapshot("xabcd");
    after.revision = "read-2";
    CHECK(verified(before, additions, receipt(after), after));
    auto ack = receipt(after);
    ack.occurrenceKeys.clear();
    CHECK(matchesEffects(before, additions, after));
    CHECK(!verified(before, additions, ack, after));
    ack = receipt(after);
    ack.playlistId = "another";
    CHECK(!verified(before, additions, ack, after));
    ack = receipt(after);
    ack.revision = "lost";
    CHECK(!verified(before, additions, ack, after));
    ack = receipt(after);
    std::swap(ack.occurrenceKeys[0], ack.occurrenceKeys[1]);
    CHECK(!verified(before, additions, ack, after));
    ack = receipt(after);
    ack.occurrenceKeys.resize(1);
    CHECK(verified(before, additions, ack, after));
    after.items[3].addedAtMs = 456;
    CHECK(!verified(before, additions, receipt(after), after));
    after.items[3].addedAtMs.reset();
    after.items[3].occurrenceKey = "unrelated";
    CHECK(!verified(before, additions, receipt(after), after));
    after.items.pop_back();
    CHECK(!matchesEffects(before, additions, after));
    CHECK(!verified(before, additions, receipt(after), after));

    const auto rebuild = plan(before, queue, "readd");
    CHECK(rebuild.readded == 1 && rebuild.added == 1 && rebuild.ops.size() == 3);
    CHECK(rebuild.ops[0].op == "remove" && rebuild.ops[0].occurrenceKey == "set-c");
    CHECK(rebuild.ops[1].item == "x" && rebuild.ops[2].item == "c");
    CHECK(rebuild.affected.size() == 1 && int64Field(rebuild.affected.front(), "added_at_ms") == 123);
    CHECK(!strField(rebuild.preview(before), "warning").empty());
    CHECK(!rebuild.confirmed(Json{{"confirmed", true}}));
    CHECK(rebuild.confirmed(Json{{"confirmed", true}, {"confirm_readd", true}}));
    after = snapshot("xcabd");
    after.revision = "read-2";
    CHECK(!verified(before, rebuild, receipt(after), after));
    after.items[1].occurrenceKey = "replacement";
    CHECK(verified(before, rebuild, receipt(after), after));
    after.complete = false;
    CHECK(!verified(before, rebuild, receipt(after), after));

    // Independently enumerate all shorter head lengths and simulate the wire operations.
    std::string order = "abcdx";
    do {
        const auto p = plan(before, desired(order), "readd");
        CHECK(p.error.empty());
        std::string retained = "abcd", head;
        for (const auto &op : p.ops) {
            if (op.op == "remove") {
                if (const auto pos = retained.find(op.item); pos != std::string::npos)
                    retained.erase(pos, op.item.size());
            } else if (op.op == "add") {
                head += op.item;
            } else {
                CHECK(false);
            }
        }
        CHECK(head + retained == order);
        for (std::size_t n = 0; n < head.size(); ++n) {
            std::string untouched = "abcd";
            for (const char id : order.substr(0, n)) std::erase(untouched, id);
            CHECK(untouched != order.substr(n));
        }
    } while (std::next_permutation(order.begin(), order.end()));

    auto change = plan(before, queue, "switch-manual");
    CHECK(change.ops.size() == 1 && change.ops.front().op == "set_ordering");
    CHECK(strField(change.ops.front().toJson(), "ordering") == "manual");
    after = snapshot("dcab", "manual");
    after.revision = "revealed";
    CHECK(verified(before, change, receipt(after), after));
    CHECK(!sameSnapshot(before, after));
    auto voteOrder = before;
    voteOrder.ordering = "top-voted";
    const auto blocked = plan(voteOrder, queue, "add");
    CHECK(blocked.ops.empty() && boolField(blocked.preview(voteOrder), "can_switch_manual"));
    CHECK(!blocked.confirmed(Json{{"confirmed", true}}));
    CHECK(!plan(after, queue, "manual").error.empty());
    const auto moves = plan(after, desired("cdab"), "manual");
    CHECK(moves.moved == 1 && moves.ops.front().occurrenceKey == "set-c"
          && moves.ops.front().beforeOccurrenceKey == "set-d");
    auto moved = snapshot("cdab", "manual");
    CHECK(verified(after, moves, receipt(moved), moved));
    after.items[0].item = "foreign";
    CHECK(!verified(before, change, receipt(after), after));

    CHECK(sameSnapshot(before, before));
    auto drift = before;
    drift.ordering = "oldest-first";
    CHECK(!sameSnapshot(before, drift));
    drift = before;
    std::swap(drift.items[1], drift.items[2]);
    CHECK(!sameSnapshot(before, drift));
    drift = before;
    drift.availableOrderings.clear();
    CHECK(!sameSnapshot(before, drift));
    CHECK(!plan(drift, queue, "switch-manual").error.empty());
    drift = before;
    drift.nextCursor = "more";
    CHECK(!complete(drift));
    drift = before;
    drift.totalCount = 5;
    CHECK(!complete(drift));
    drift = before;
    drift.items[0].occurrenceKey = "set-b";
    CHECK(!complete(drift));
    drift.items[0].occurrenceKey = "synthetic:0";
    CHECK(!complete(drift));
    drift = before;
    drift.editable = false;
    CHECK(!sameSnapshot(before, drift));
    drift = before;
    drift.collectionKind = "generated";
    CHECK(!plan(drift, queue, "add").error.empty());
    drift = before;
    drift.items[0].item = "b";
    CHECK(!plan(drift, queue, "add").error.empty());
    CHECK(!plan(before, desired("xx"), "add").error.empty());
    auto duplicates = desired("bb");
    duplicates[0].key = "set-b";
    duplicates[1].key = "set-a";
    CHECK(!plan(drift, duplicates, "readd").error.empty());
    drift.ordering = "manual";
    CHECK(plan(drift, duplicates, "manual").moved == 1);
    std::cout << "Remote playlist offline checks passed, including 120 head permutations\n";
    return 0;
}

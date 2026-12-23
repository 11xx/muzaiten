#include "runtime/RemotePlaylist.h"
#include "runtime/JsonQt.h"
#include "native/Json.h"

#include <QDebug>
#include <algorithm>

using namespace Qt::StringLiterals;
using namespace RemotePlaylist;
using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

#define CHECK(expr) do { if (!(expr)) { qCritical() << "Failed" << __LINE__ << #expr; return 1; } } while (false)

static ExtensionPlaylistDetail snapshot(const QString &ids, const QString &order = u"newest-first"_s)
{
    ExtensionPlaylistDetail result;
    result.playlistId = u"synthetic-list"_s;
    result.title = u"Offline fixture"_s;
    result.revision = u"read-1"_s;
    result.editable = result.complete = true;
    result.collectionKind = u"finite"_s;
    result.ordering = order;
    result.availableOrderings = {u"manual"_s};
    for (const auto id : ids) {
        auto &row = result.items.emplaceBack();
        row.item = id;
        row.occurrenceKey = u"set-"_s + id;
        row.track.title = "Song " + QString(id).toStdString();
    }
    return result;
}

static QVector<Row> desired(const QString &ids)
{
    QVector<Row> rows;
    for (const auto id : ids) rows.append({QString(id), {}, {}, {}});
    return rows;
}

static ExtensionPlaylistApplyResult receipt(const ExtensionPlaylistDetail &after)
{
    ExtensionPlaylistApplyResult result{after.playlistId, after.revision, {}};
    for (const auto &entry : after.items) result.occurrenceKeys.append({entry.item, entry.occurrenceKey});
    return result;
}

static int selectedEdits()
{
    auto before = snapshot(u"abc"_s);
    before.items[1].item = u"a"_s;
    before.items[0].addedAtMs = 100;
    before.items[1].addedAtMs = 200;
    Json items = Json::array();
    for (const auto &entry : before.items) {
        Json row{{"occurrence_id", jsonqt::jstr(u"local-"_s + entry.occurrenceKey)},
                 {"occurrence_key", jsonqt::jstr(entry.occurrenceKey)},
                 {"source", Json{{"service", "video"}, {"key", jsonqt::jstr(entry.item)}}},
                 {"listing", Json{{"service", "music"}, {"key", jsonqt::jstr(entry.item)}}}};
        if (!entry.addedAtMs) row["added_at_ms"] = 300;
        items.push_back(std::move(row));
    }
    const Json basis{{"id", "saved"}, {"revision", "local-1"}, {"key", jsonqt::jstr(before.playlistId)},
                     {"extension", "provider"}, {"account", "owner"}, {"generation", 1}, {"service", "music"},
                     {"collection_kind", "finite"}, {"complete", true}, {"ordering", jsonqt::jstr(before.ordering)},
                     {"title", jsonqt::jstr(before.title)}, {"count", 3}, {"total_count", 3}, {"items", items}};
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
    CHECK(p.error.isEmpty() && p.ops.size() == 2 && p.removed == 1 && p.newTitle == u"New");
    CHECK(p.ops[0].op == u"remove" && p.ops[0].occurrenceKey == u"set-b" && p.ops[0].item == u"a");
    CHECK(p.ops[1].op == u"rename" && jsonqt::qstr(p.ops[1].toJson(), "title") == u"New");
    CHECK(p.expected.size() == 2 && p.expected[0].key == u"set-a" && p.expected[1].addedAtMs == 300);
    CHECK(jsonqt::intField(p.affected[0], "position") == 2 && jsonqt::int64Field(p.affected[0], "added_at_ms") == 200);
    CHECK(jsonqt::intField(p.preview(before), "removed") == 1 && jsonqt::qstr(p.preview(before), "new_title") == u"New");
    CHECK(!p.confirmed(Json::object()) && !p.confirmed(Json{{"confirmed", "true"}}) && p.confirmed(Json{{"confirmed", true}}));
    CHECK(!plan(before, desired(u"ac"_s), u"selected"_s).error.isEmpty());
    CHECK(plan(before, {{u"a"_s, u"set-a"_s, {}, {}}}, u"add"_s).ops.isEmpty());
    auto after = before;
    after.items.removeAt(1);
    after.title = u"New"_s;
    after.revision = u"read-2"_s;
    CHECK(verified(before, p, receipt(after), after));
    auto ack = receipt(after);
    ack.occurrenceKeys.clear();
    CHECK(!verified(before, p, ack, after));
    auto wrong = after;
    wrong.title = before.title;
    CHECK(!verified(before, p, receipt(wrong), wrong));
    wrong = after;
    wrong.items[0].occurrenceKey = u"set-b"_s;
    CHECK(!verified(before, p, receipt(wrong), wrong));
    wrong = after;
    wrong.items[0].addedAtMs.reset();
    CHECK(!verified(before, p, receipt(wrong), wrong));
    wrong = after;
    wrong.items[1].addedAtMs = 301;
    CHECK(!verified(before, p, receipt(wrong), wrong));
    wrong = after;
    wrong.items.swapItemsAt(0, 1);
    CHECK(!verified(before, p, receipt(wrong), wrong));
    wrong = after;
    wrong.complete = false;
    CHECK(!verified(before, p, receipt(wrong), wrong));
    auto single = preview;
    single["title"] = jsonqt::jstr(before.title);
    const auto removal = planSelected(before, basis, single, Json::array({1}));
    CHECK(removal.ops.size() == 1 && removal.newTitle.isEmpty());
    single = preview;
    single["items"] = items;
    single["count"] = 3;
    const auto titleOnly = planSelected(before, basis, single, Json::array({4}));
    CHECK(titleOnly.ops.size() == 1 && titleOnly.removed == 0 && titleOnly.expected.size() == 3);
    CHECK(!planSelected(before, basis, preview, Json::array({4})).error.isEmpty());
    CHECK(!planSelected(before, basis, preview, Json::array({1})).error.isEmpty());
    CHECK(!planSelected(before, basis, preview, Json::array()).error.isEmpty());
    CHECK(!planSelected(before, basis, preview, Json::array({1, 1, 4})).error.isEmpty());
    CHECK(!planSelected(before, basis, preview, Json::array({1, 2, 4})).error.isEmpty());
    CHECK(!planSelected(before, basis, preview, Json::array({1, 3, 4})).error.isEmpty());
    auto bad = preview;
    auto forged = remove;
    forged["occurrence_id"] = "local-set-a";
    bad["hunks"] = Json::array({forged, rename});
    CHECK(!planSelected(before, basis, bad, both).error.isEmpty());
    bad = preview;
    bad["generation"] = 2;
    CHECK(!planSelected(before, basis, bad, both).error.isEmpty());
    bad = basis;
    bad["complete"] = false;
    CHECK(!planSelected(before, bad, preview, both).error.isEmpty());
    bad = basis;
    bad["total_count"] = 4;
    CHECK(!planSelected(before, bad, preview, both).error.isEmpty());
    auto foreign = items.at(1);
    foreign["source_account"] = "other";
    bad = basis;
    bad["items"] = Json::array({items.at(0), foreign, items.at(2)});
    CHECK(!planSelected(before, bad, preview, both).error.isEmpty());
    for (int i = 0; i < 6; ++i) {
        auto drift = before;
        if (i == 0) drift.title = u"Unexpected"_s;
        if (i == 1) drift.items[1].occurrenceKey = u"other"_s;
        if (i == 2) drift.items[1].item = u"other"_s;
        if (i == 3) drift.items.removeLast();
        if (i == 4) drift.editable = false;
        if (i == 5) drift.ordering = u"manual"_s;
        CHECK(!planSelected(drift, basis, preview, both).error.isEmpty());
    }
    Json removals = Json::array();
    for (size_t i = 0; i < items.size(); ++i)
        removals.push_back(Json{{"id", static_cast<int>(i + 1)}, {"kind", "remove"}, {"from", static_cast<int>(i)}, {"to", -1},
                                {"occurrence_id", items.at(i).at("occurrence_id")}});
    auto empty = preview;
    empty["hunks"] = removals;
    empty["title"] = jsonqt::jstr(before.title);
    empty["items"] = Json::array();
    empty["count"] = 0;
    CHECK(!planSelected(before, basis, empty, Json::array({1, 2})).error.isEmpty());
    const auto clear = planSelected(before, basis, empty, Json::array({1, 2, 3}));
    CHECK(clear.removed == 3 && clear.ops.size() == 3 && clear.expected.isEmpty());
    after.items.clear();
    after.title = before.title;
    CHECK(verified(before, clear, receipt(after), after));
    return 0;
}

static int createAndSyncPlans()
{
    // 1. mode: "create" planning, preview, and verification.
    CHECK(!planCreate(u"   "_s, {}, {}).error.isEmpty());
    CHECK(!planCreate(QString::fromLatin1("Bad\0Name", 8), {}, {}).error.isEmpty());
    CHECK(!planCreate(u"Ok"_s, QString::fromLatin1("Bad\0Desc", 8), {}).error.isEmpty());
    CHECK(!planCreate(u"Ok"_s, {}, {{u" "_s, {}, {}, {}}}).error.isEmpty());

    const auto emptyCreate = planCreate(u"  Fresh Empty  "_s, u"Notes"_s, {});
    CHECK(emptyCreate.error.isEmpty() && emptyCreate.isCreate() && emptyCreate.newTitle == u"Fresh Empty");
    CHECK(emptyCreate.added == 0 && emptyCreate.ops.size() == 1 && emptyCreate.ops[0].op == u"create");
    CHECK(emptyCreate.ops[0].title == u"Fresh Empty" && emptyCreate.ops[0].description == u"Notes"
          && emptyCreate.ops[0].items.isEmpty());
    CHECK(!emptyCreate.confirmed(Json::object()) && emptyCreate.confirmed(Json{{"confirmed", true}}));
    const auto emptyPreview = emptyCreate.createPreview(2);
    CHECK(jsonqt::boolField(emptyPreview, "create") && jsonqt::intField(emptyPreview, "add_count") == 0
          && jsonqt::intField(emptyPreview, "skipped_count") == 2 && jsonqt::boolField(emptyPreview, "can_commit"));
    auto createdEmpty = snapshot(u""_s, u"manual"_s);
    createdEmpty.playlistId = u"new-1"_s;
    createdEmpty.title = u"Fresh Empty"_s;
    createdEmpty.revision = u"r-1"_s;
    CHECK(verifiedCreate(emptyCreate, receipt(createdEmpty), createdEmpty));

    const auto filledCreate = planCreate(u"Road Trip"_s, {}, desired(u"xyz"_s));
    CHECK(filledCreate.error.isEmpty() && filledCreate.added == 3 && filledCreate.ops.size() == 1);
    CHECK(filledCreate.ops[0].items == QStringList({u"x"_s, u"y"_s, u"z"_s}));
    const auto filledPreview = filledCreate.createPreview(1);
    CHECK(jsonqt::fieldArray(filledPreview, "items").size() == 3 && jsonqt::intField(filledPreview, "skipped") == 1);
    auto createdFilled = snapshot(u"xyz"_s, u"manual"_s);
    createdFilled.playlistId = u"new-2"_s;
    createdFilled.title = u"Road Trip"_s;
    createdFilled.revision = u"r-2"_s;
    CHECK(verifiedCreate(filledCreate, receipt(createdFilled), createdFilled));
    auto wrongTitle = createdFilled;
    wrongTitle.title = u"Other"_s;
    CHECK(!verifiedCreate(filledCreate, receipt(wrongTitle), wrongTitle));
    auto wrongOrder = createdFilled;
    wrongOrder.items.swapItemsAt(0, 1);
    CHECK(!verifiedCreate(filledCreate, receipt(wrongOrder), wrongOrder));

    // 2. Unified mode: "sync" in manual ordering: remove + move + add + rename in one plan.
    auto live = snapshot(u"abcd"_s, u"manual"_s);
    live.items[1].addedAtMs = 555;
    QVector<Row> target{
        {u"c"_s, u"set-c"_s, u"Song c"_s, {}},
        {u"a"_s, u"set-a"_s, u"Song a"_s, {}},
        {u"d"_s, u"set-d"_s, u"Song d"_s, {}},
        {u"x"_s, {}, u"Song x"_s, {}},
    };
    const auto synced = planSync(live, target, u"Renamed Mix"_s, /*sourceComplete=*/true);
    CHECK(synced.error.isEmpty() && synced.mode == u"sync");
    CHECK(synced.removed == 1 && synced.moved == 1 && synced.added == 1 && synced.newTitle == u"Renamed Mix");
    CHECK(synced.ops.size() == 4);
    CHECK(synced.ops[0].op == u"remove" && synced.ops[0].occurrenceKey == u"set-b");
    CHECK(synced.ops[1].op == u"move_before" && synced.ops[1].occurrenceKey == u"set-c"
          && synced.ops[1].beforeOccurrenceKey == u"set-a");
    CHECK(synced.ops[2].op == u"add" && synced.ops[2].item == u"x");
    CHECK(synced.ops[3].op == u"rename" && synced.ops[3].title == u"Renamed Mix");
    CHECK(synced.affected.size() == 1 && jsonqt::intField(synced.affected[0], "position") == 2
          && jsonqt::int64Field(synced.affected[0], "added_at_ms") == 555);
    const auto syncPreview = synced.preview(live);
    CHECK(jsonqt::boolField(syncPreview, "can_commit") && !jsonqt::boolField(syncPreview, "partial_source"));
    CHECK(jsonqt::qstr(syncPreview, "new_title") == u"Renamed Mix"
          && !jsonqt::qstr(syncPreview, "warning").isEmpty());
    auto afterSync = snapshot(u"cadx"_s, u"manual"_s);
    afterSync.title = u"Renamed Mix"_s;
    afterSync.revision = u"read-2"_s;
    afterSync.items[3].occurrenceKey = u"set-x-new"_s;
    CHECK(verified(live, synced, receipt(afterSync), afterSync));

    // Duplicate-safe removal by occurrence_key in sync mode.
    auto dupLive = snapshot(u"abc"_s, u"manual"_s);
    dupLive.items[1].item = u"a"_s; // [a(set-a), a(set-b), c(set-c)]
    const auto dupSync = planSync(dupLive, {{u"a"_s, u"set-b"_s, {}, {}}, {u"c"_s, u"set-c"_s, {}, {}}},
                                  dupLive.title, true);
    CHECK(dupSync.error.isEmpty() && dupSync.removed == 1 && dupSync.ops.size() == 1);
    CHECK(dupSync.ops[0].op == u"remove" && dupSync.ops[0].occurrenceKey == u"set-a");

    // Newest-first sync removes deleted tracks, adds new tracks at head, and renames without re-add.
    auto newest = snapshot(u"abc"_s, u"newest-first"_s);
    const auto newestSync = planSync(newest, desired(u"xac"_s), u"Updated"_s, true);
    CHECK(newestSync.error.isEmpty() && newestSync.removed == 1 && newestSync.added == 1
          && newestSync.readded == 0 && newestSync.newTitle == u"Updated");
    auto afterNewest = snapshot(u"xac"_s, u"newest-first"_s);
    afterNewest.title = u"Updated"_s;
    afterNewest.revision = u"read-3"_s;
    afterNewest.items[0].occurrenceKey = u"set-x-new"_s;
    CHECK(verified(newest, newestSync, receipt(afterNewest), afterNewest));

    // Partial-source safety: NEVER generate removals when sourceComplete is false!
    const auto partialSync = planSync(live, desired(u"ax"_s), live.title, /*sourceComplete=*/false);
    CHECK(partialSync.error.isEmpty() && partialSync.partialSource);
    CHECK(partialSync.removed == 0 && partialSync.added == 1);
    CHECK(partialSync.expected.size() == 5);
    CHECK(jsonqt::boolField(partialSync.preview(live), "partial_source"));
    CHECK(!jsonqt::qstr(partialSync.preview(live), "warning").isEmpty());

    // Already in sync produces empty ops and can_commit == false.
    const auto noopSync = planSync(live, desired(u"abcd"_s), live.title, true);
    CHECK(noopSync.error.isEmpty() && noopSync.ops.isEmpty() && !jsonqt::boolField(noopSync.preview(live), "can_commit"));

    return 0;
}

int main()
{
    CHECK(selectedEdits() == 0);
    CHECK(createAndSyncPlans() == 0);
    ExtensionPlaylistList list;
    list.playlists.append({u"id"_s, u"Editable"_s, {}, -1, true});
    list.playlists.append({u"locked"_s, u"Locked"_s, u"r1"_s, 4, false});
    CHECK(editableTargets(list).size() == 1);
    CHECK(jsonqt::qstr(editableTargets(list).front(), "id") == u"id"_s);
    CHECK(editableTargets(list, u"locked"_s).empty());

    auto before = snapshot(u"abcd"_s);
    before.items[2].addedAtMs = 123;
    const auto queue = desired(u"xcabd"_s);
    auto additions = plan(before, queue, u"add"_s);
    CHECK(additions.ops.size() == 1 && additions.ops.front().item == u"x");
    CHECK(additions.expected.front().item == u"x" && additions.expected.at(1).item == u"a");
    CHECK(!additions.confirmed(Json::object()));
    auto after = snapshot(u"xabcd"_s);
    after.revision = u"read-2"_s;
    CHECK(verified(before, additions, receipt(after), after));
    auto ack = receipt(after);
    ack.occurrenceKeys.clear();
    CHECK(matchesEffects(before, additions, after));
    CHECK(!verified(before, additions, ack, after));
    ack = receipt(after);
    ack.playlistId = u"another"_s;
    CHECK(!verified(before, additions, ack, after));
    ack = receipt(after);
    ack.revision = u"lost"_s;
    CHECK(!verified(before, additions, ack, after));
    ack = receipt(after);
    ack.occurrenceKeys.swapItemsAt(0, 1);
    CHECK(!verified(before, additions, ack, after));
    ack = receipt(after);
    ack.occurrenceKeys.resize(1);
    CHECK(verified(before, additions, ack, after));
    after.items[3].addedAtMs = 456;
    CHECK(!verified(before, additions, receipt(after), after));
    after.items[3].addedAtMs.reset();
    after.items[3].occurrenceKey = u"unrelated"_s;
    CHECK(!verified(before, additions, receipt(after), after));
    after.items.removeLast();
    CHECK(!matchesEffects(before, additions, after));
    CHECK(!verified(before, additions, receipt(after), after));

    const auto rebuild = plan(before, queue, u"readd"_s);
    CHECK(rebuild.readded == 1 && rebuild.added == 1 && rebuild.ops.size() == 3);
    CHECK(rebuild.ops[0].op == u"remove" && rebuild.ops[0].occurrenceKey == u"set-c");
    CHECK(rebuild.ops[1].item == u"x" && rebuild.ops[2].item == u"c");
    CHECK(rebuild.affected.size() == 1 && jsonqt::int64Field(rebuild.affected.front(), "added_at_ms") == 123);
    CHECK(!jsonqt::qstr(rebuild.preview(before), "warning").isEmpty());
    CHECK(!rebuild.confirmed(Json{{"confirmed", true}}));
    CHECK(rebuild.confirmed(Json{{"confirmed", true}, {"confirm_readd", true}}));
    after = snapshot(u"xcabd"_s);
    after.revision = u"read-2"_s;
    CHECK(!verified(before, rebuild, receipt(after), after));
    after.items[1].occurrenceKey = u"replacement"_s;
    CHECK(verified(before, rebuild, receipt(after), after));
    after.complete = false;
    CHECK(!verified(before, rebuild, receipt(after), after));

    // Independently enumerate all shorter head lengths and simulate the wire operations.
    auto order = u"abcdx"_s;
    do {
        const auto p = plan(before, desired(order), u"readd"_s);
        CHECK(p.error.isEmpty());
        QString retained = u"abcd"_s, head;
        for (const auto &op : p.ops) {
            if (op.op == u"remove") retained.remove(op.item);
            else if (op.op == u"add") head += op.item;
            else CHECK(false);
        }
        CHECK(head + retained == order);
        for (qsizetype n = 0; n < head.size(); ++n) {
            auto untouched = u"abcd"_s;
            for (const auto id : order.left(n)) untouched.remove(id);
            CHECK(untouched != order.mid(n));
        }
    } while (std::next_permutation(order.begin(), order.end()));

    auto change = plan(before, queue, u"switch-manual"_s);
    CHECK(change.ops.size() == 1 && change.ops.first().op == u"set_ordering");
    CHECK(jsonqt::qstr(change.ops.first().toJson(), "ordering") == u"manual"_s);
    after = snapshot(u"dcab"_s, u"manual"_s);
    after.revision = u"revealed"_s;
    CHECK(verified(before, change, receipt(after), after));
    CHECK(!sameSnapshot(before, after));
    auto voteOrder = before;
    voteOrder.ordering = u"top-voted"_s;
    const auto blocked = plan(voteOrder, queue, u"add"_s);
    CHECK(blocked.ops.isEmpty() && jsonqt::boolField(blocked.preview(voteOrder), "can_switch_manual"));
    CHECK(!blocked.confirmed(Json{{"confirmed", true}}));
    CHECK(!plan(after, queue, u"manual"_s).error.isEmpty());
    const auto moves = plan(after, desired(u"cdab"_s), u"manual"_s);
    CHECK(moves.moved == 1 && moves.ops.first().occurrenceKey == u"set-c"
          && moves.ops.first().beforeOccurrenceKey == u"set-d");
    auto moved = snapshot(u"cdab"_s, u"manual"_s);
    CHECK(verified(after, moves, receipt(moved), moved));
    after.items[0].item = u"foreign"_s;
    CHECK(!verified(before, change, receipt(after), after));

    CHECK(sameSnapshot(before, before));
    auto drift = before;
    drift.ordering = u"oldest-first"_s;
    CHECK(!sameSnapshot(before, drift));
    drift = before;
    drift.items.swapItemsAt(1, 2);
    CHECK(!sameSnapshot(before, drift));
    drift = before;
    drift.availableOrderings.clear();
    CHECK(!sameSnapshot(before, drift));
    CHECK(!plan(drift, queue, u"switch-manual"_s).error.isEmpty());
    drift = before;
    drift.nextCursor = u"more"_s;
    CHECK(!complete(drift));
    drift = before;
    drift.totalCount = 5;
    CHECK(!complete(drift));
    drift = before;
    drift.items[0].occurrenceKey = u"set-b"_s;
    CHECK(!complete(drift));
    drift.items[0].occurrenceKey = u"synthetic:0"_s;
    CHECK(!complete(drift));
    drift = before;
    drift.editable = false;
    CHECK(!sameSnapshot(before, drift));
    drift = before;
    drift.collectionKind = u"generated"_s;
    CHECK(!plan(drift, queue, u"add"_s).error.isEmpty());
    drift = before;
    drift.items[0].item = u"b"_s;
    CHECK(!plan(drift, queue, u"add"_s).error.isEmpty());
    CHECK(!plan(before, desired(u"xx"_s), u"add"_s).error.isEmpty());
    auto duplicates = desired(u"bb"_s);
    duplicates[0].key = u"set-b"_s;
    duplicates[1].key = u"set-a"_s;
    CHECK(!plan(drift, duplicates, u"readd"_s).error.isEmpty());
    drift.ordering = u"manual"_s;
    CHECK(plan(drift, duplicates, u"manual"_s).moved == 1);
    qInfo() << "Remote playlist offline checks passed, including 120 head permutations";
    return 0;
}

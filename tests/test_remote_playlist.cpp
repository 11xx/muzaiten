#include "runtime/RemotePlaylist.h"

#include <QDebug>
#include <algorithm>

using namespace Qt::StringLiterals;
using namespace RemotePlaylist;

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
        row.track.title = u"Song "_s + id;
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
    QJsonArray items;
    for (const auto &entry : before.items) {
        QJsonObject row{{"occurrence_id", u"local-"_s + entry.occurrenceKey}, {"occurrence_key", entry.occurrenceKey},
                        {"source", QJsonObject{{"service", "video"}, {"key", entry.item}}},
                        {"listing", QJsonObject{{"service", "music"}, {"key", entry.item}}}};
        if (!entry.addedAtMs) row.insert("added_at_ms", 300);
        items.append(row);
    }
    const QJsonObject basis{{"id", "saved"}, {"revision", "local-1"}, {"key", before.playlistId},
                            {"extension", "provider"}, {"account", "owner"}, {"generation", 1}, {"service", "music"},
                            {"collection_kind", "finite"}, {"complete", true}, {"ordering", before.ordering},
                            {"title", before.title}, {"count", 3}, {"total_count", 3}, {"items", items}};
    const QJsonObject remove{{"id", 1}, {"kind", "remove"}, {"occurrence_id", "local-set-b"}, {"from", 1}, {"to", -1}};
    const QJsonObject rename{{"id", 4}, {"kind", "rename"}, {"title", "New"}};
    const QJsonArray hunks{remove, QJsonObject{{"id", 2}, {"kind", "add"}},
                           QJsonObject{{"id", 3}, {"kind", "move"}}, rename};
    auto preview = basis;
    preview.insert("stale", false);
    preview.insert("hunks", hunks);
    preview.insert("title", "New");
    preview.insert("count", 2);
    preview.insert("items", QJsonArray{items.at(0), items.at(2)});
    const QJsonArray both{1, 4};
    const auto p = planSelected(before, basis, preview, both);
    CHECK(p.error.isEmpty() && p.ops.size() == 2 && p.removed == 1 && p.newTitle == u"New");
    CHECK(p.ops[0].op == u"remove" && p.ops[0].occurrenceKey == u"set-b" && p.ops[0].item == u"a");
    CHECK(p.ops[1].op == u"rename" && p.ops[1].toJson().value("title") == "New");
    CHECK(p.expected.size() == 2 && p.expected[0].key == u"set-a" && p.expected[1].addedAtMs == 300);
    CHECK(p.affected[0].toObject().value("position") == 2 && p.affected[0].toObject().value("added_at_ms") == 200);
    CHECK(p.preview(before).value("removed") == 1 && p.preview(before).value("new_title") == "New");
    CHECK(!p.confirmed({}) && !p.confirmed({{"confirmed", "true"}}) && p.confirmed({{"confirmed", true}}));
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
    single.insert("title", before.title);
    const auto removal = planSelected(before, basis, single, {1});
    CHECK(removal.ops.size() == 1 && removal.newTitle.isEmpty());
    single = preview;
    single.insert("items", items);
    single.insert("count", 3);
    const auto titleOnly = planSelected(before, basis, single, {4});
    CHECK(titleOnly.ops.size() == 1 && titleOnly.removed == 0 && titleOnly.expected.size() == 3);
    CHECK(!planSelected(before, basis, preview, {4}).error.isEmpty());
    CHECK(!planSelected(before, basis, preview, {1}).error.isEmpty());
    CHECK(!planSelected(before, basis, preview, {}).error.isEmpty());
    CHECK(!planSelected(before, basis, preview, {1, 1, 4}).error.isEmpty());
    CHECK(!planSelected(before, basis, preview, {1, 2, 4}).error.isEmpty());
    CHECK(!planSelected(before, basis, preview, {1, 3, 4}).error.isEmpty());
    auto bad = preview;
    auto forged = remove;
    forged.insert("occurrence_id", "local-set-a");
    bad.insert("hunks", QJsonArray{forged, rename});
    CHECK(!planSelected(before, basis, bad, both).error.isEmpty());
    bad = preview;
    bad.insert("generation", 2);
    CHECK(!planSelected(before, basis, bad, both).error.isEmpty());
    bad = basis;
    bad.insert("complete", false);
    CHECK(!planSelected(before, bad, preview, both).error.isEmpty());
    bad = basis;
    bad.insert("total_count", 4);
    CHECK(!planSelected(before, bad, preview, both).error.isEmpty());
    auto foreign = items.at(1).toObject();
    foreign.insert("source_account", "other");
    bad = basis;
    bad.insert("items", QJsonArray{items.at(0), foreign, items.at(2)});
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
    QJsonArray removals;
    for (int i = 0; i < items.size(); ++i)
        removals.append(QJsonObject{{"id", i + 1}, {"kind", "remove"}, {"from", i}, {"to", -1},
                                    {"occurrence_id", items.at(i).toObject()["occurrence_id"]}});
    auto empty = preview;
    empty.insert("hunks", removals);
    empty.insert("title", before.title);
    empty.insert("items", QJsonArray{});
    empty.insert("count", 0);
    CHECK(!planSelected(before, basis, empty, {1, 2}).error.isEmpty());
    const auto clear = planSelected(before, basis, empty, {1, 2, 3});
    CHECK(clear.removed == 3 && clear.ops.size() == 3 && clear.expected.isEmpty());
    after.items.clear();
    after.title = before.title;
    CHECK(verified(before, clear, receipt(after), after));
    return 0;
}

int main()
{
    CHECK(selectedEdits() == 0);
    ExtensionPlaylistList list;
    list.playlists.append({u"id"_s, u"Editable"_s, {}, -1, true});
    list.playlists.append({u"locked"_s, u"Locked"_s, u"r1"_s, 4, false});
    CHECK(editableTargets(list).size() == 1);
    CHECK(editableTargets(list).first().toObject().value(u"id"_s) == u"id"_s);
    CHECK(editableTargets(list, u"locked"_s).isEmpty());

    auto before = snapshot(u"abcd"_s);
    before.items[2].addedAtMs = 123;
    const auto queue = desired(u"xcabd"_s);
    auto additions = plan(before, queue, u"add"_s);
    CHECK(additions.ops.size() == 1 && additions.ops.front().item == u"x");
    CHECK(additions.expected.front().item == u"x" && additions.expected.at(1).item == u"a");
    CHECK(!additions.confirmed({}));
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
    CHECK(rebuild.affected.size() == 1 && rebuild.affected.first().toObject().value(u"added_at_ms"_s) == 123);
    CHECK(!rebuild.preview(before).value(u"warning"_s).toString().isEmpty());
    CHECK(!rebuild.confirmed({{u"confirmed"_s, true}}));
    CHECK(rebuild.confirmed({{u"confirmed"_s, true}, {u"confirm_readd"_s, true}}));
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
    CHECK(change.ops.first().toJson().value(u"ordering"_s) == u"manual"_s);
    after = snapshot(u"dcab"_s, u"manual"_s);
    after.revision = u"revealed"_s;
    CHECK(verified(before, change, receipt(after), after));
    CHECK(!sameSnapshot(before, after));
    auto voteOrder = before;
    voteOrder.ordering = u"top-voted"_s;
    const auto blocked = plan(voteOrder, queue, u"add"_s);
    CHECK(blocked.ops.isEmpty() && blocked.preview(voteOrder).value(u"can_switch_manual"_s).toBool());
    CHECK(!blocked.confirmed({{u"confirmed"_s, true}}));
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

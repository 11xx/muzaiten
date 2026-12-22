#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"
#include "runtime/ObservedPlaylists.h"
#include "extensions/ServiceRouting.h"
#include "runtime/QueueSession.h"

#include <QCoreApplication>
#include <QTemporaryDir>

namespace {
using Object = QJsonObject;
using Array = QJsonArray;

class SilentBackend final : public PlaybackBackend {
public:
    State state() const override { return State::Stopped; }
    bool hasSource() const override { return false; }
    qint64 position() const override { return 0; }
    qint64 duration() const override { return 0; }
    void setProfile(const PlaybackProfile &) override {}
    void prepareNext(const QString &) override {}
    void play(const QString &) override {}
    void loadPaused(const QString &) override {}
    void pause() override {}
    void resume() override {}
    void stop() override {}
    void seek(qint64) override {}
    void setVolume(double) override {}
};

Track track(const QString &key)
{
    Track t;
    t.path = MediaRef{"music", key}.toUri();
    t.title = key;
    t.extensionConnectionId = "c1";
    return t;
}

Object row(const QString &key, const QString &occurrence)
{
    return {{"title", key}, {"kind", "track"}, {"occurrence_key", occurrence},
            {"source", Object{{"service", "music"}, {"item", "track"}, {"key", key}}}};
}

Object detail(const Array &rows, bool more)
{
    return {{"kind", "item"}, {"collection_kind", "finite"}, {"ordering", "manual"},
            {"account_pin", "one"},
            {"session", Object{{"extension_id", "music"}, {"connection_id", "c1"}, {"connection_generation", 1}}},
            {"item", Object{{"kind", "playlist"}, {"title", "Mix"},
                             {"source", Object{{"service", "music"}, {"item", "playlist"}, {"key", "PL"}}}}},
            {"items", rows}, {"total_count", 4}, {"has_more", more}};
}

Array hunks(const Object &reply, const QString &kind, bool recommendations = false)
{
    Array selected;
    for (const auto &h : reply["hunks"].toArray()) {
        const auto change = h.toObject();
        if (change["kind"] == kind && change["recommendation"].toBool() == recommendations)
            selected.append(change["id"]);
    }
    return selected;
}

Object request(const Object &reply, const QString &action, Object args = {})
{
    args.insert("action", action);
    args.insert("id", reply["id"]);
    args.insert("diff_token", reply["diff_token"]);
    return args;
}
} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
#define CHECK(...) do { if (!(__VA_ARGS__)) { qCritical("Line %d: %s", __LINE__, #__VA_ARGS__); return 1; } } while (false)
    QTemporaryDir dir;
    CHECK(dir.isValid());
    AppPaths::Profile profile;
    profile.data = dir.filePath("data");
    ObservedPlaylists store(profile);
    const auto routing = [](QString connection, QString pin) {
        ExtensionRouteEntry p;
        p.id = "music";
        p.valid = p.enabled = p.usesConnections = p.grantedMediaResolve = true;
        p.services = {"music"};
        p.activeConnectionId = connection;
        p.activeAccountId = pin;
        p.accountPinsByConnection.insert(connection, pin);
        return ServiceRoutingTable::build({p});
    };
    Database db("draft-lib");
    PlaylistDatabase playlists("draft-pl");
    auto missing = row("unavailable", "missing");
    missing.insert("playable", "unplayable");
    Array original{row("same", "first"), missing, row("same", "second")};
    const auto source = store.observe(detail(original, true));
    const auto id = source["id"].toString();
    CHECK(!id.isEmpty());
    QString queueId;
    {
        SettingsStore state(dir.filePath("state.sqlite"));
        CHECK(state.isOpen());
        PlayerCore player(new SilentBackend());
        QueueSession session(player, db, playlists, state, nullptr);
        CHECK(session.loadQueueState());
        player.resetQueue({track("same"), track("same")}, 0);
        session.linkObserved(source, {"first", "second"});
        CHECK(session.observedId() == id);
        queueId = session.queueId();
        const auto clean = session.observedDiff(store, {});
        CHECK(clean["items"].toArray().size() == 3 && clean["hunks"].toArray().isEmpty());
        player.removeRows({1});
        player.appendTracks({track("tail")});
        auto tail = row("tail", "tail");
        tail.insert("added_at_ms", 1700000000123LL);
        tail.insert("release", Object{{"title", "Recorded release"}});
        session.setServiceRoutingProvider([&] { return routing("c1", "two"); });
        CHECK(session.appendObservedPage(store, id, source["revision"].toString(), detail({tail}, false), {}, {}).isEmpty());
        session.setServiceRoutingProvider([&] { return routing("c1", "one"); });
        const auto accepted = session.appendObservedPage(store, id, source["revision"].toString(),
            detail({tail}, false), {player.queue().last().queueOccurrenceId}, {0});
        const auto archive = store.read(id);
        CHECK(!accepted.isEmpty() && archive["revision"] == accepted && archive["complete"].toBool());
        CHECK(archive["items"].toArray().last().toObject()["added_at_ms"].toInteger() == 1700000000123LL);
        CHECK(archive["items"].toArray().last().toObject()["release"] == tail["release"]);
        player.appendTracks({track("detour"), track("manual"), track("pick1"), track("pick2")});
        session.markDetours({player.queue().at(2).queueOccurrenceId});
        session.markGenerated({player.queue().at(4).queueOccurrenceId, player.queue().at(5).queueOccurrenceId});
        auto changes = session.observedDiff(store, {});
        CHECK(changes["complete"].toBool() && !changes["stale"].toBool());
        CHECK(hunks(changes, "remove").size() == 1 && hunks(changes, "add").size() == 1);
        CHECK(hunks(changes, "add", true).size() == 2);
        CHECK(changes["items"].toArray()[1].toObject()["title"] == "unavailable");
        CHECK(session.observedDiff(store, request(clean, "reset"))["code"] == "stale-precondition");
        changes = session.observedDiff(store, request(changes, "rename", {{"name", "Local"}}));
        CHECK(hunks(changes, "rename").size() == 1);
        session.saveQueueState();
    }
    SettingsStore state(dir.filePath("state.sqlite"));
    CHECK(state.isOpen());
    PlayerCore player(new SilentBackend());
    QueueSession session(player, db, playlists, state, nullptr);
    CHECK(session.loadQueueState() && session.queueId() == queueId && session.observedId() == id);
    auto changes = session.observedDiff(store, {});
    CHECK(hunks(changes, "add", true).size() == 2 && hunks(changes, "add").size() == 1);
    CHECK(changes["title"] == "Local" && session.generatedOccurrenceIds().size() == 2);
    auto selected = hunks(changes, "rename");
    selected.append(hunks(changes, "add", true).first());
    const Object picks{{"hunk_ids", selected}};
    const auto preview = session.observedDiff(store, request(changes, "preview", picks));
    CHECK(preview["items"].toArray().size() == 5 && store.read(id)["title"] == "Mix");
    const auto pick = preview["items"].toArray().last().toObject();
    CHECK(pick["queue_source"].toBool() && pick["source_account"] == "one");
    changes = session.observedDiff(store, request(changes, "apply", picks));
    CHECK(store.read(id)["title"] == "Local" && store.read(id)["count"].toInt() == 5);
    CHECK(hunks(changes, "add", true).size() == 1 && hunks(changes, "remove").size() == 1);
    CHECK(store.history(id).size() >= 3);
    changes = session.observedDiff(store, request(changes, "revert", {{"hunk_ids", hunks(changes, "remove")}}));
    CHECK(hunks(changes, "remove").isEmpty() && player.queue().size() == 7);
    const auto fork = session.observedDiff(store, request(changes, "fork", {{"name", "Copy"}}));
    CHECK(fork["independent"].toBool() && fork["count"].toInt() == 6);
    CHECK(session.observedDiff(store, request(changes, "detach"))["accepted"].toBool());
    CHECK(!session.hasObservedLink() && session.observedDiff(store, {})["code"] == "no-linked-playlist");
    changes = session.observedDiff(store, {{"id", id}});
    CHECK(hunks(changes, "add", true).size() == 1);
    changes = session.observedDiff(store, request(changes, "apply", {{"include_recommendations", true}}));
    CHECK(hunks(changes, "add", true).isEmpty() && hunks(changes, "add").size() == 1);
    changes = session.observedDiff(store, request(changes, "reset"));
    CHECK(changes["hunks"].toArray().isEmpty());
    changes = session.observedDiff(store, request(changes, "move", {{"index", 0}, {"to", 2}}));
    CHECK(!hunks(changes, "move").isEmpty());
    changes = session.observedDiff(store, request(changes, "undo"));
    CHECK(hunks(changes, "move").isEmpty());
    changes = session.observedDiff(store, request(changes, "remove", {{"index", 1}}));
    CHECK(hunks(changes, "remove").size() == 1);
    changes = session.observedDiff(store, request(changes, "add", {{"queue_index", 0}}));
    CHECK(hunks(changes, "add").size() == 1);
    const auto saved = store.read(id);
    CHECK(!store.commit(id, saved["revision"].toString(), saved["items"].toArray(), nullptr, "Concurrent").isEmpty());
    CHECK(session.observedDiff(store, request(changes, "apply", {{"hunk_ids", hunks(changes, "remove")}}))
              ["code"] == "stale-precondition");
    changes = session.observedDiff(store, {{"id", id}});
    CHECK(changes["stale"].toBool());
    CHECK(session.observedDiff(store, request(changes, "reset"))["title"] == "Concurrent");
    CHECK(store.read(id, source["revision"].toString())["count"].toInt() == 3);

    // Distinct occurrences of the same recording must survive replay in
    // draft order, even when a non-playing row occupies a source position.
    const auto replay = store.fork("Replay", {original[0], missing, original[2], row("tail", "tail")});
    const auto replayId = replay["id"].toString();
    const auto baseRows = replay["items"].toArray();
    CHECK(!replayId.isEmpty() && baseRows.size() == 4);
    const auto occurrence = [&](int i) { return baseRows[i].toObject()["occurrence_id"].toString(); };
    const auto readReplay = [&] { return session.observedDiff(store, {{"id", replayId}}); };
    const auto startReplay = [&] {
        session.markQueueAsSpontaneous({}, /*preserveGenerated=*/false);
        player.resetQueue({track("same"), track("same"), track("tail")}, 0);
        session.linkObserved(replay, {occurrence(0), occurrence(2), occurrence(3)}, {0, 2, 3}, true);
    };
    startReplay();
    CHECK(session.observedId() == replayId);
    auto edited = session.observedDiff(store, request(readReplay(), "remove", {{"index", 0}}));
    edited = session.observedDiff(store, request(edited, "move", {{"index", 2}, {"to", 0}}));
    CHECK(edited["items"].toArray() == Array{baseRows[3], baseRows[1], baseRows[2]});
    const auto previousQueue = session.queueId();
    session.markQueueAsSpontaneous({}, /*preserveGenerated=*/false);
    CHECK(session.queueId() != previousQueue && !session.hasObservedLink());
    player.resetQueue({track("tail"), track("same")}, 0);
    session.linkObserved(replay, {occurrence(3), occurrence(2)}, {0, 2}, true);
    CHECK(session.observedId() == replayId);
    player.removeRows({1});
    CHECK(readReplay()["items"].toArray() == Array{baseRows[3], baseRows[1]});

    // A catalogue replay of the original rows cannot adopt conflicting
    // edits. A subsequent native removal belongs only to the fresh queue.
    session.markQueueAsSpontaneous({}, /*preserveGenerated=*/false);
    player.resetQueue({track("same"), track("same"), track("tail")}, 0);
    session.linkObserved(replay, {"first", "second", "tail"}, {0, 2, 3});
    CHECK(!session.hasObservedLink());
    player.removeRows({2});
    CHECK(readReplay()["items"].toArray() == Array{baseRows[3], baseRows[1]});
    CHECK(readReplay()["can_undo"].toBool());

    // A move alone conflicts too, even though every service key matches.
    const auto reset = session.observedDiff(store, request(readReplay(), "reset"));
    const auto moved = session.observedDiff(store, request(reset, "move", {{"index", 3}, {"to", 0}}));
    CHECK(!hunks(moved, "move").isEmpty());
    session.markQueueAsSpontaneous({}, /*preserveGenerated=*/false);
    player.resetQueue({track("same"), track("same"), track("tail")}, 0);
    session.linkObserved(replay, {"first", "second", "tail"}, {0, 2, 3});
    CHECK(!session.hasObservedLink());
    player.removeRows({1});
    CHECK(readReplay()["items"] == moved["items"]);

    // Detach before either form of Clear. Even a pending removal that
    // hasn't reached the save timer belongs in the retained draft.
    for (bool keepCurrent : {false, true}) {
        CHECK(session.observedDiff(store, request(readReplay(), "reset"))["items"].toArray() == baseRows);
        startReplay();
        CHECK(session.observedId() == replayId);
        player.removeRows({1});
        CHECK(session.detachObservedQueue());
        if (keepCurrent) player.clearKeepingCurrent();
        else player.clearAll();
        CHECK(!session.hasObservedLink() && player.queue().size() == (keepCurrent ? 1 : 0));
        session.saveQueueState();
        const auto retained = readReplay();
        CHECK(!retained["linked"].toBool() && retained["can_undo"].toBool());
        CHECK(retained["items"].toArray() == Array{baseRows[0], baseRows[1], baseRows[3]});
        CHECK(hunks(retained, "remove").size() == 1);
        CHECK(session.observedDiff(store, request(retained, "undo"))["items"].toArray() == baseRows);
    }

    // Explicit removals can intentionally exhaust the playable projection
    // and then the draft itself. Both remain editable and undoable.
    startReplay();
    player.removeRows({0, 1, 2});
    CHECK(player.queue().isEmpty() && session.hasObservedLink());
    CHECK(readReplay()["items"].toArray() == Array{baseRows[1]});
    const auto empty = session.observedDiff(store, request(readReplay(), "remove", {{"index", 0}}));
    CHECK(empty["items"].toArray().isEmpty() && hunks(empty, "remove").size() == 4);
    CHECK(session.observedDiff(store, request(empty, "undo"))["items"].toArray() == Array{baseRows[1]});
    CHECK(session.detachObservedQueue());

    // A pending edit belongs to the stable account, including when a
    // replacement connection starts again at generation one.
    auto visit = [&](QString connection, int generation, bool more) {
        auto rows = original;
        if (!more) rows.append(row("tail", "tail"));
        auto page = detail(rows, more);
        page.insert("account_pin", "stable");
        page.insert("session", Object{{"extension_id", "music"}, {"connection_id", connection},
                                      {"connection_generation", generation}});
        return store.observe(page);
    };
    const auto initial = visit("a", 2, true);
    const auto readDraft = [&] { return session.observedDiff(store, {{"id", initial["id"]}}); };
    CHECK(hunks(session.observedDiff(store, request(readDraft(), "remove", {{"index", 0}})), "remove").size() == 1);
    const auto entire = visit("a", 3, false);
    CHECK(entire["complete"].toBool() && !readDraft()["stale"].toBool() && readDraft()["items"].toArray().size() == 3);
    CHECK(visit("a", 4, false)["revision"] == entire["revision"]);
    CHECK(visit("returned", 1, false)["revision"] == entire["revision"]);
    CHECK(!readDraft()["stale"].toBool() && hunks(readDraft(), "remove").size() == 1);

    auto noKeys = detail({row("same", ""), missing, row("same", "")}, true);
    noKeys.insert("account_pin", "second");
    session.setServiceRoutingProvider([&] { return routing("two", "second"); });
    noKeys.insert("session", Object{{"extension_id", "music"}, {"connection_id", "two"}, {"connection_generation", 1}});
    const auto independent = store.observe(noKeys);
    player.resetQueue({track("same"), track("same")}, 0);
    session.linkObserved(independent, {"", ""}, {0, 2});
    CHECK(session.hasObservedLink());
    auto byPosition = session.observedDiff(store, {});
    CHECK(byPosition["items"].toArray().size() == 3);
    byPosition = session.observedDiff(store, request(byPosition, "move", {{"index", 2}, {"to", 0}}));
    CHECK(!hunks(byPosition, "move").isEmpty());
    byPosition = session.observedDiff(store, request(byPosition, "undo"));
    CHECK(byPosition["hunks"].toArray().isEmpty());

    // A page with no playable tracks still contributes source coverage.
    const auto other = independent["id"].toString();
    auto page = noKeys;
    page.insert("total_count", 7);
    auto silent = missing;
    silent.insert("occurrence_key", "silent");
    page.insert("items", Array{silent});
    auto revision = session.appendObservedPage(store, other, independent["revision"].toString(), page, {}, {});
    CHECK(!revision.isEmpty() && store.read(other)["count"] == 4 && !store.read(other)["complete"].toBool());
    auto duplicate = row("same", "another");
    duplicate.insert("added_at_ms", 1700000000000LL);
    auto unavailable = missing;
    unavailable.insert("occurrence_key", "unavailable-again");
    page.insert("items", Array{duplicate, unavailable, row("same", "")});
    page.insert("has_more", false);
    player.appendTracks({track("same"), track("same")});
    const QStringList added{player.queue().at(2).queueOccurrenceId, player.queue().at(3).queueOccurrenceId};
    const auto done = session.appendObservedPage(store, other, revision, page, added, {0, 2});
    const auto full = store.read(other);
    const auto reviewed = session.observedDiff(store, {});
    CHECK(full["revision"] == done && full["complete"].toBool() && full["count"] == 7);
    CHECK(!reviewed["stale"].toBool() && reviewed["items"] == full["items"] && reviewed["hunks"].toArray().isEmpty());
    const auto rows = full["items"].toArray();
    CHECK(rows[0].toObject()["occurrence_id"] == independent["items"].toArray()[0].toObject()["occurrence_id"]);
    CHECK(rows[4].toObject()["occurrence_key"] == "another" && rows[4].toObject()["added_at_ms"] == duplicate["added_at_ms"]);
    CHECK(rows[5].toObject()["playable"] == "unplayable");
    CHECK(rows[6].toObject()["occurrence_id"] != rows[0].toObject()["occurrence_id"]);
    player.removeRows({3});
    const auto removed = session.observedDiff(store, {});
    CHECK(removed["hunks"].toArray().size() == 1);
    CHECK(removed["hunks"].toArray()[0].toObject()["occurrence_id"] == rows[6].toObject()["occurrence_id"]);

    // A separate refresh can supersede the queue's cursor. Late replies
    // and account mismatches must not manufacture additions or regress it.
    const auto shortRead = store.observe(noKeys);
    CHECK(store.read(other)["revision"] == done);
    player.appendTracks({track("same")});
    CHECK(session.appendObservedPage(store, other, revision, page,
        {player.queue().last().queueOccurrenceId}, {0}).isEmpty());
    CHECK(session.appendObservedPage(store, other, shortRead["revision"].toString(),
        detail({row("same", "different-account")}, false), {}, {}).isEmpty());
    CHECK(store.read(other)["latest_observation"] == shortRead["revision"]);
    CHECK(hunks(session.observedDiff(store, {}), "add").isEmpty());
    page.insert("has_more", true);
    revision = session.appendObservedPage(store, other, shortRead["revision"].toString(), page, {}, {});
    CHECK(!revision.isEmpty() && store.read(other)["revision"] == done && store.read(other, revision)["count"] == 6);
    CHECK(!session.observedDiff(store, {})["stale"].toBool());
    auto rename = session.observedDiff(store, request(session.observedDiff(store, {}), "rename", {{"name", "Pinned"}}));
    const auto pinned = session.observedDiff(store, request(rename, "apply", {{"hunk_ids", hunks(rename, "rename")}}));
    CHECK(pinned["local"].toBool());
    page.insert("items", Array{row("last", "last")});
    page.insert("has_more", false);
    player.appendTracks({track("last")});
    const auto terminal = session.appendObservedPage(store, other, revision, page,
        {player.queue().last().queueOccurrenceId}, {0});
    CHECK(!terminal.isEmpty() && store.read(other, terminal)["complete"].toBool());
    CHECK(store.read(other)["revision"] == pinned["revision"] && store.read(other)["title"] == "Pinned");
    const auto afterPage = session.observedDiff(store, {});
    CHECK(!afterPage["stale"].toBool() && afterPage["items"] == pinned["items"] && afterPage["hunks"] == pinned["hunks"]);

    // Finite page spliced before manual enqueue additions keeps page rows linked,
    // preserves manual additions at the end of the draft, never edits upstream,
    // and survives queue save/restore intact.
    {
        auto finiteP1 = detail({row("a", "k1"), missing, row("b", "k2")}, true);
        finiteP1.insert("account_pin", "stable-finite");
        finiteP1.insert("session", Object{{"extension_id", "music"}, {"connection_id", "c-fin"}, {"connection_generation", 1}});
        session.setServiceRoutingProvider([&] { return routing("c-fin", "stable-finite"); });
        const auto obs1 = store.observe(finiteP1);
        const auto finId = obs1["id"].toString();
        CHECK(!finId.isEmpty());
        auto makeFinTrack = [](const QString &key) {
            Track t = track(key);
            t.extensionConnectionId = "c-fin";
            return t;
        };
        session.markQueueAsSpontaneous({}, /*preserveGenerated=*/false);
        player.resetQueue({makeFinTrack("a"), makeFinTrack("b")}, 0);
        session.linkObserved(obs1, {"k1", "k2"});
        CHECK(session.observedId() == finId);
        const QString finQueueId = session.queueId();

        // User enqueues X and Y manually before Page 2 arrives.
        player.appendTracks({makeFinTrack("manual-x"), makeFinTrack("manual-y")});
        CHECK(player.queue().size() == 4);

        // Page 2 arrives and splices at index 2 (after P1, before manual-x and manual-y).
        const QStringList page2Ids = player.insertContinuationTracksAt(2, {makeFinTrack("c"), makeFinTrack("d")});
        CHECK(page2Ids.size() == 2 && player.queue().size() == 6);
        CHECK(player.queue().at(2).title == "c" && player.queue().at(3).title == "d");
        CHECK(player.queue().at(4).title == "manual-x" && player.queue().at(5).title == "manual-y");

        auto finiteP2 = finiteP1;
        finiteP2.insert("items", Array{row("c", "k3"), row("d", "k4")});
        finiteP2.insert("total_count", 5);
        finiteP2.insert("has_more", false);
        const auto obs2Rev = session.appendObservedPage(store, finId, obs1["revision"].toString(),
                                                        finiteP2, page2Ids, {0, 1});
        CHECK(!obs2Rev.isEmpty());
        // Upstream observed playlist must contain ONLY provider items, never manual-x/manual-y.
        const auto upstream = store.read(finId);
        CHECK(upstream["revision"] == obs2Rev && upstream["complete"].toBool() && upstream["count"].toInt() == 5);
        const auto diff = session.observedDiff(store, {});
        CHECK(!diff["stale"].toBool());
        CHECK(diff["items"].toArray().size() == 7);
        CHECK(diff["items"].toArray()[0].toObject()["title"] == "a");
        CHECK(diff["items"].toArray()[1].toObject()["title"] == "unavailable");
        CHECK(diff["items"].toArray()[2].toObject()["title"] == "b");
        CHECK(diff["items"].toArray()[3].toObject()["title"] == "c");
        CHECK(diff["items"].toArray()[4].toObject()["title"] == "d");
        CHECK(diff["items"].toArray()[5].toObject()["title"] == "manual-x");
        CHECK(diff["items"].toArray()[6].toObject()["title"] == "manual-y");
        // Only manual-x and manual-y are additions; zero false moves or removals; neither is a recommendation.
        CHECK(hunks(diff, "add").size() == 2);
        CHECK(hunks(diff, "add", true).isEmpty());
        CHECK(hunks(diff, "move").isEmpty());
        CHECK(hunks(diff, "remove").isEmpty());
        // Page 2 occurrences must not be misclassified as detours or generated picks.
        for (const QString &occ : page2Ids) {
            CHECK(!session.ephemeralOccurrenceIds().contains(occ));
            CHECK(!session.generatedOccurrenceIds().contains(occ));
        }
        CHECK(!session.generatedOccurrenceIds().contains(player.queue().at(4).queueOccurrenceId));
        CHECK(!session.generatedOccurrenceIds().contains(player.queue().at(5).queueOccurrenceId));

        // Save and restore into a fresh PlayerCore + QueueSession.
        session.saveQueueState();
        PlayerCore restoredPlayer(new SilentBackend());
        QueueSession restoredSession(restoredPlayer, db, playlists, state, nullptr);
        restoredSession.setServiceRoutingProvider([&] { return routing("c-fin", "stable-finite"); });
        CHECK(restoredSession.loadQueueState());
        CHECK(restoredSession.queueId() == finQueueId && restoredSession.observedId() == finId);
        CHECK(restoredPlayer.queue().size() == 6);
        CHECK(restoredPlayer.queue().at(2).title == "c" && restoredPlayer.queue().at(3).title == "d");
        CHECK(restoredPlayer.queue().at(4).title == "manual-x" && restoredPlayer.queue().at(5).title == "manual-y");
        const auto restoredDiff = restoredSession.observedDiff(store, {});
        CHECK(!restoredDiff["stale"].toBool() && hunks(restoredDiff, "add").size() == 2);
        CHECK(hunks(restoredDiff, "move").isEmpty() && hunks(restoredDiff, "remove").isEmpty());
        CHECK(restoredSession.generatedOccurrenceIds().isEmpty());

        // Direct supplied-track add to an unlinked observed playlist draft (no queue row required).
        PlayerCore unlinkedPlayer(new SilentBackend());
        QueueSession unlinkedSession(unlinkedPlayer, db, playlists, state, nullptr);
        unlinkedSession.setServiceRoutingProvider([&] { return routing("c-fin", "stable-finite"); });
        CHECK(unlinkedPlayer.queue().isEmpty());
        Object directPage = detail({row("base1", "ok1")}, false);
        Object directItem = directPage["item"].toObject();
        Object directSrc = directItem["source"].toObject();
        directSrc.insert("key", "PL-DIRECT");
        directItem.insert("source", directSrc);
        directPage.insert("item", directItem);
        directPage.insert("total_count", 1);
        const auto directObs = store.observe(directPage);
        const QString directId = directObs["id"].toString();
        CHECK(!directId.isEmpty());
        const auto addedNoToken = unlinkedSession.observedDiff(store, {
            {"id", directId},
            {"action", "add"},
            {"items", Array{
                Object{
                    {"path", MediaRef{"music", "ext-direct-1"}.toUri()},
                    {"title", "Direct Extension Song"},
                    {"artist", "Direct Artist"},
                    {"album", "Direct Album"},
                    {"duration_ms", 198000},
                    {"extension_connection_id", "c-fin"},
                },
            }},
        });
        CHECK(!addedNoToken.contains("error"));
        CHECK(addedNoToken["items"].toArray().size() == 2);
        CHECK(addedNoToken["items"].toArray().at(1).toObject()["title"] == "Direct Extension Song");
        CHECK(hunks(addedNoToken, "add").size() == 1);
        // Upstream observed archive stays unmodified (no automatic upstream sync).
        CHECK(store.read(directId)["items"].toArray().size() == 1);
        // Stale explicit diff_token is still rejected even for direct add.
        const auto badTok = unlinkedSession.observedDiff(store, {
            {"id", directId},
            {"action", "add"},
            {"diff_token", "wrong-token"},
            {"paths", Array{MediaRef{"music", "ext-direct-2"}.toUri()}},
        });
        CHECK(badTok["code"] == "stale-precondition");
    }
    return 0;
}

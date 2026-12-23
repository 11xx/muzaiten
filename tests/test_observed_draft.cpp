#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"
#include "runtime/ObservedPlaylists.h"
#include "extensions/ServiceRouting.h"
#include "runtime/QueueSession.h"

#include "runtime/JsonQt.h"
#include "native/Json.h"

#include <QCoreApplication>
#include <QTemporaryDir>

namespace {
using Object = muzaiten::native::Json;
using Array = muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

class SilentBackend final : public PlaybackBackend {
public:
    State state() const override { return State::Stopped; }
    bool hasSource() const override { return false; }
    std::int64_t position() const override { return 0; }
    std::int64_t duration() const override { return 0; }
    void setProfile(const PlaybackProfile &) override {}
    void prepareNext(const std::string &) override {}
    void play(const std::string &) override {}
    void loadPaused(const std::string &) override {}
    void pause() override {}
    void resume() override {}
    void stop() override {}
    void seek(std::int64_t) override {}
    void setVolume(double) override {}
};

Track track(const QString &key)
{
    Track t;
    t.path = MediaRef{"music", key.toStdString()}.toUri();
    t.title = key.toStdString();
    t.extensionConnectionId = "c1";
    return t;
}

Object row(const QString &key, const QString &occurrence)
{
    return Object{{"title", jsonqt::jstr(key)}, {"kind", "track"}, {"occurrence_key", jsonqt::jstr(occurrence)},
                  {"source", Object{{"service", "music"}, {"item", "track"}, {"key", jsonqt::jstr(key)}}}};
}

Object detail(const Array &rows, bool more)
{
    return Object{{"kind", "item"}, {"collection_kind", "finite"}, {"ordering", "manual"},
                  {"account_pin", "one"},
                  {"session", Object{{"extension_id", "music"}, {"connection_id", "c1"}, {"connection_generation", 1}}},
                  {"item", Object{{"kind", "playlist"}, {"title", "Mix"},
                                  {"source", Object{{"service", "music"}, {"item", "playlist"}, {"key", "PL"}}}}},
                  {"items", rows}, {"total_count", 4}, {"has_more", more}};
}

Array hunks(const Object &reply, const QString &kind, bool recommendations = false)
{
    Array selected = Array::array();
    for (const auto &change : jsonqt::fieldArray(reply, "hunks")) {
        if (jsonqt::qstr(change, "kind") == kind && jsonqt::boolField(change, "recommendation") == recommendations)
            selected.push_back(jsonqt::fieldValue(change, "id"));
    }
    return selected;
}

Object request(const Object &reply, const QString &action, Object args = Object::object())
{
    args["action"] = jsonqt::jstr(action);
    args["id"] = jsonqt::fieldValue(reply, "id");
    args["diff_token"] = jsonqt::fieldValue(reply, "diff_token");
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
    profile.data = dir.filePath("data").toStdString();
    ObservedPlaylists store(profile);
    const auto routing = [](QString connection, QString pin) {
        ExtensionRouteEntry p;
        p.id = "music";
        p.valid = p.enabled = p.usesConnections = p.grantedMediaResolve = true;
        p.services = {"music"};
        p.activeConnectionId = connection.toStdString();
        p.activeAccountId = pin.toStdString();
        p.accountPinsByConnection[connection.toStdString()] = pin.toStdString();
        return ServiceRoutingTable::build({p});
    };
    Database db("draft-lib");
    PlaylistDatabase playlists("draft-pl");
    auto missing = row("unavailable", "missing");
    missing["playable"] = "unplayable";
    Array original = Array::array({row("same", "first"), missing, row("same", "second")});
    const auto source = store.observe(detail(original, true));
    const auto id = jsonqt::qstr(source, "id");
    CHECK(!id.isEmpty());
    QString queueId;
    {
        SettingsStore state(dir.filePath("state.sqlite").toStdString());
        CHECK(state.isOpen());
        PlayerCore player(new SilentBackend());
        QueueSession session(player, db, playlists, state);
        CHECK(session.loadQueueState());
        player.resetQueue({track("same"), track("same")}, 0);
        session.linkObserved(source, {"first", "second"});
        CHECK(session.observedId() == id);
        queueId = session.queueId();
        const auto clean = session.observedDiff(store, Object::object());
        CHECK(jsonqt::fieldArray(clean, "items").size() == 3 && jsonqt::fieldArray(clean, "hunks").empty());
        player.removeRows({1});
        player.appendTracks({track("tail")});
        auto tail = row("tail", "tail");
        tail["added_at_ms"] = 1700000000123LL;
        tail["release"] = Object{{"title", "Recorded release"}};
        session.setServiceRoutingProvider([&] { return routing("c1", "two"); });
        CHECK(session.appendObservedPage(store, id, jsonqt::qstr(source, "revision"), detail(Array::array({tail}), false), {}, {}).isEmpty());
        session.setServiceRoutingProvider([&] { return routing("c1", "one"); });
        const auto accepted = session.appendObservedPage(store, id, jsonqt::qstr(source, "revision"),
            detail(Array::array({tail}), false), {QString::fromStdString(player.queue().back().queueOccurrenceId)}, {0});
        const auto archive = store.read(id);
        CHECK(!accepted.isEmpty() && jsonqt::qstr(archive, "revision") == accepted && jsonqt::boolField(archive, "complete"));
        CHECK(jsonqt::int64Field(jsonqt::fieldArray(archive, "items").back(), "added_at_ms") == 1700000000123LL);
        CHECK(jsonqt::fieldObject(jsonqt::fieldArray(archive, "items").back(), "release") == tail["release"]);
        player.appendTracks({track("detour"), track("manual"), track("pick1"), track("pick2")});
        session.markDetours({QString::fromStdString(player.queue().at(2).queueOccurrenceId)});
        session.markGenerated({QString::fromStdString(player.queue().at(4).queueOccurrenceId),
                               QString::fromStdString(player.queue().at(5).queueOccurrenceId)});
        auto changes = session.observedDiff(store, Object::object());
        CHECK(jsonqt::boolField(changes, "complete") && !jsonqt::boolField(changes, "stale"));
        CHECK(hunks(changes, "remove").size() == 1 && hunks(changes, "add").size() == 1);
        CHECK(hunks(changes, "add", true).size() == 2);
        CHECK(jsonqt::qstr(jsonqt::fieldArray(changes, "items")[1], "title") == "unavailable");
        CHECK(jsonqt::qstr(session.observedDiff(store, request(clean, "reset")), "code") == "stale-precondition");
        changes = session.observedDiff(store, request(changes, "rename", Object{{"name", "Local"}}));
        CHECK(hunks(changes, "rename").size() == 1);
        session.saveQueueState();
    }
    SettingsStore state(dir.filePath("state.sqlite").toStdString());
    CHECK(state.isOpen());
    PlayerCore player(new SilentBackend());
    QueueSession session(player, db, playlists, state);
    CHECK(session.loadQueueState() && session.queueId() == queueId && session.observedId() == id);
    auto changes = session.observedDiff(store, Object::object());
    CHECK(hunks(changes, "add", true).size() == 2 && hunks(changes, "add").size() == 1);
    CHECK(jsonqt::qstr(changes, "title") == "Local" && session.generatedOccurrenceIds().size() == 2);
    auto selected = hunks(changes, "rename");
    selected.push_back(hunks(changes, "add", true).front());
    const Object picks{{"hunk_ids", selected}};
    const auto preview = session.observedDiff(store, request(changes, "preview", picks));
    CHECK(jsonqt::fieldArray(preview, "items").size() == 5 && jsonqt::qstr(store.read(id), "title") == "Mix");
    const auto pick = jsonqt::fieldArray(preview, "items").back();
    CHECK(jsonqt::boolField(pick, "queue_source") && jsonqt::qstr(pick, "source_account") == "one");
    changes = session.observedDiff(store, request(changes, "apply", picks));
    CHECK(jsonqt::qstr(store.read(id), "title") == "Local" && jsonqt::intField(store.read(id), "count") == 5);
    CHECK(hunks(changes, "add", true).size() == 1 && hunks(changes, "remove").size() == 1);
    CHECK(store.history(id).size() >= 3);
    changes = session.observedDiff(store, request(changes, "revert", Object{{"hunk_ids", hunks(changes, "remove")}}));
    CHECK(hunks(changes, "remove").empty() && player.queue().size() == 7);
    const auto fork = session.observedDiff(store, request(changes, "fork", Object{{"name", "Copy"}}));
    CHECK(jsonqt::boolField(fork, "independent") && jsonqt::intField(fork, "count") == 6);
    CHECK(jsonqt::boolField(session.observedDiff(store, request(changes, "detach")), "accepted"));
    CHECK(!session.hasObservedLink() && jsonqt::qstr(session.observedDiff(store, Object::object()), "code") == "no-linked-playlist");
    changes = session.observedDiff(store, Object{{"id", jsonqt::jstr(id)}});
    CHECK(hunks(changes, "add", true).size() == 1);
    changes = session.observedDiff(store, request(changes, "apply", Object{{"include_recommendations", true}}));
    CHECK(hunks(changes, "add", true).empty() && hunks(changes, "add").size() == 1);
    changes = session.observedDiff(store, request(changes, "reset"));
    CHECK(jsonqt::fieldArray(changes, "hunks").empty());
    changes = session.observedDiff(store, request(changes, "move", Object{{"index", 0}, {"to", 2}}));
    CHECK(!hunks(changes, "move").empty());
    changes = session.observedDiff(store, request(changes, "undo"));
    CHECK(hunks(changes, "move").empty());
    changes = session.observedDiff(store, request(changes, "remove", Object{{"index", 1}}));
    CHECK(hunks(changes, "remove").size() == 1);
    changes = session.observedDiff(store, request(changes, "add", Object{{"queue_index", 0}}));
    CHECK(hunks(changes, "add").size() == 1);
    const auto saved = store.read(id);
    CHECK(!store.commit(id, jsonqt::qstr(saved, "revision"), jsonqt::fieldArray(saved, "items"), nullptr, "Concurrent").empty());
    CHECK(jsonqt::qstr(session.observedDiff(store, request(changes, "apply", Object{{"hunk_ids", hunks(changes, "remove")}})),
              "code") == "stale-precondition");
    changes = session.observedDiff(store, Object{{"id", jsonqt::jstr(id)}});
    CHECK(jsonqt::boolField(changes, "stale"));
    CHECK(jsonqt::qstr(session.observedDiff(store, request(changes, "reset")), "title") == "Concurrent");
    CHECK(jsonqt::intField(store.read(id, jsonqt::qstr(source, "revision")), "count") == 3);

    // Distinct occurrences of the same recording must survive replay in
    // draft order, even when a non-playing row occupies a source position.
    const auto replay = store.fork("Replay", Array::array({original[0], missing, original[2], row("tail", "tail")}));
    const auto replayId = jsonqt::qstr(replay, "id");
    const auto baseRows = jsonqt::fieldArray(replay, "items");
    CHECK(!replayId.isEmpty() && baseRows.size() == 4);
    const auto occurrence = [&](size_t i) { return jsonqt::qstr(baseRows[i], "occurrence_id"); };
    const auto readReplay = [&] { return session.observedDiff(store, Object{{"id", jsonqt::jstr(replayId)}}); };
    const auto startReplay = [&] {
        session.markQueueAsSpontaneous({}, /*preserveGenerated=*/false);
        player.resetQueue({track("same"), track("same"), track("tail")}, 0);
        session.linkObserved(replay, {occurrence(0), occurrence(2), occurrence(3)}, {0, 2, 3}, true);
    };
    startReplay();
    CHECK(session.observedId() == replayId);
    auto edited = session.observedDiff(store, request(readReplay(), "remove", Object{{"index", 0}}));
    edited = session.observedDiff(store, request(edited, "move", Object{{"index", 2}, {"to", 0}}));
    CHECK(jsonqt::fieldArray(edited, "items") == Array::array({baseRows[3], baseRows[1], baseRows[2]}));
    const auto previousQueue = session.queueId();
    session.markQueueAsSpontaneous({}, /*preserveGenerated=*/false);
    CHECK(session.queueId() != previousQueue && !session.hasObservedLink());
    player.resetQueue({track("tail"), track("same")}, 0);
    session.linkObserved(replay, {occurrence(3), occurrence(2)}, {0, 2}, true);
    CHECK(session.observedId() == replayId);
    player.removeRows({1});
    CHECK(jsonqt::fieldArray(readReplay(), "items") == Array::array({baseRows[3], baseRows[1]}));

    // A catalogue replay of the original rows cannot adopt conflicting
    // edits. A subsequent native removal belongs only to the fresh queue.
    session.markQueueAsSpontaneous({}, /*preserveGenerated=*/false);
    player.resetQueue({track("same"), track("same"), track("tail")}, 0);
    session.linkObserved(replay, {"first", "second", "tail"}, {0, 2, 3});
    CHECK(!session.hasObservedLink());
    player.removeRows({2});
    CHECK(jsonqt::fieldArray(readReplay(), "items") == Array::array({baseRows[3], baseRows[1]}));
    CHECK(jsonqt::boolField(readReplay(), "can_undo"));

    // A move alone conflicts too, even though every service key matches.
    const auto reset = session.observedDiff(store, request(readReplay(), "reset"));
    const auto moved = session.observedDiff(store, request(reset, "move", Object{{"index", 3}, {"to", 0}}));
    CHECK(!hunks(moved, "move").empty());
    session.markQueueAsSpontaneous({}, /*preserveGenerated=*/false);
    player.resetQueue({track("same"), track("same"), track("tail")}, 0);
    session.linkObserved(replay, {"first", "second", "tail"}, {0, 2, 3});
    CHECK(!session.hasObservedLink());
    player.removeRows({1});
    CHECK(jsonqt::fieldArray(readReplay(), "items") == jsonqt::fieldArray(moved, "items"));

    // Detach before either form of Clear. Even a pending removal that
    // hasn't reached the save timer belongs in the retained draft.
    for (bool keepCurrent : {false, true}) {
        CHECK(jsonqt::fieldArray(session.observedDiff(store, request(readReplay(), "reset")), "items") == baseRows);
        startReplay();
        CHECK(session.observedId() == replayId);
        player.removeRows({1});
        CHECK(session.detachObservedQueue());
        if (keepCurrent) player.clearKeepingCurrent();
        else player.clearAll();
        CHECK(!session.hasObservedLink() && player.queue().size() == (keepCurrent ? 1 : 0));
        session.saveQueueState();
        const auto retained = readReplay();
        CHECK(!jsonqt::boolField(retained, "linked") && jsonqt::boolField(retained, "can_undo"));
        CHECK(jsonqt::fieldArray(retained, "items") == Array::array({baseRows[0], baseRows[1], baseRows[3]}));
        CHECK(hunks(retained, "remove").size() == 1);
        CHECK(jsonqt::fieldArray(session.observedDiff(store, request(retained, "undo")), "items") == baseRows);
    }

    // Explicit removals can intentionally exhaust the playable projection
    // and then the draft itself. Both remain editable and undoable.
    startReplay();
    player.removeRows({0, 1, 2});
    CHECK(player.queue().empty() && session.hasObservedLink());
    CHECK(jsonqt::fieldArray(readReplay(), "items") == Array::array({baseRows[1]}));
    const auto empty = session.observedDiff(store, request(readReplay(), "remove", Object{{"index", 0}}));
    CHECK(jsonqt::fieldArray(empty, "items").empty() && hunks(empty, "remove").size() == 4);
    CHECK(jsonqt::fieldArray(session.observedDiff(store, request(empty, "undo")), "items") == Array::array({baseRows[1]}));
    CHECK(session.detachObservedQueue());

    // A pending edit belongs to the stable account, including when a
    // replacement connection starts again at generation one.
    auto visit = [&](QString connection, int generation, bool more) {
        auto rows = original;
        if (!more) rows.push_back(row("tail", "tail"));
        auto page = detail(rows, more);
        page["account_pin"] = "stable";
        page["session"] = Object{{"extension_id", "music"}, {"connection_id", jsonqt::jstr(connection)},
                                 {"connection_generation", generation}};
        return store.observe(page);
    };
    const auto initial = visit("a", 2, true);
    const auto readDraft = [&] { return session.observedDiff(store, Object{{"id", jsonqt::fieldValue(initial, "id")}}); };
    CHECK(hunks(session.observedDiff(store, request(readDraft(), "remove", Object{{"index", 0}})), "remove").size() == 1);
    const auto entire = visit("a", 3, false);
    CHECK(jsonqt::boolField(entire, "complete") && !jsonqt::boolField(readDraft(), "stale") && jsonqt::fieldArray(readDraft(), "items").size() == 3);
    CHECK(visit("a", 4, false)["revision"] == entire["revision"]);
    CHECK(visit("returned", 1, false)["revision"] == entire["revision"]);
    CHECK(!jsonqt::boolField(readDraft(), "stale") && hunks(readDraft(), "remove").size() == 1);

    auto noKeys = detail(Array::array({row("same", ""), missing, row("same", "")}), true);
    noKeys["account_pin"] = "second";
    session.setServiceRoutingProvider([&] { return routing("two", "second"); });
    noKeys["session"] = Object{{"extension_id", "music"}, {"connection_id", "two"}, {"connection_generation", 1}};
    const auto independent = store.observe(noKeys);
    player.resetQueue({track("same"), track("same")}, 0);
    session.linkObserved(independent, {"", ""}, {0, 2});
    CHECK(session.hasObservedLink());
    auto byPosition = session.observedDiff(store, Object::object());
    CHECK(jsonqt::fieldArray(byPosition, "items").size() == 3);
    byPosition = session.observedDiff(store, request(byPosition, "move", Object{{"index", 2}, {"to", 0}}));
    CHECK(!hunks(byPosition, "move").empty());
    byPosition = session.observedDiff(store, request(byPosition, "undo"));
    CHECK(jsonqt::fieldArray(byPosition, "hunks").empty());

    // A page with no playable tracks still contributes source coverage.
    const auto other = jsonqt::qstr(independent, "id");
    auto page = noKeys;
    page["total_count"] = 7;
    auto silent = missing;
    silent["occurrence_key"] = "silent";
    page["items"] = Array::array({silent});
    auto revision = session.appendObservedPage(store, other, jsonqt::qstr(independent, "revision"), page, {}, {});
    CHECK(!revision.isEmpty() && jsonqt::intField(store.read(other), "count") == 4 && !jsonqt::boolField(store.read(other), "complete"));
    auto duplicate = row("same", "another");
    duplicate["added_at_ms"] = 1700000000000LL;
    auto unavailable = missing;
    unavailable["occurrence_key"] = "unavailable-again";
    page["items"] = Array::array({duplicate, unavailable, row("same", "")});
    page["has_more"] = false;
    player.appendTracks({track("same"), track("same")});
    const QStringList added{QString::fromStdString(player.queue().at(2).queueOccurrenceId),
                            QString::fromStdString(player.queue().at(3).queueOccurrenceId)};
    const auto done = session.appendObservedPage(store, other, revision, page, added, {0, 2});
    const auto full = store.read(other);
    const auto reviewed = session.observedDiff(store, Object::object());
    CHECK(jsonqt::qstr(full, "revision") == done && jsonqt::boolField(full, "complete") && jsonqt::intField(full, "count") == 7);
    CHECK(!jsonqt::boolField(reviewed, "stale") && jsonqt::fieldArray(reviewed, "items") == jsonqt::fieldArray(full, "items") && jsonqt::fieldArray(reviewed, "hunks").empty());
    const auto rows = jsonqt::fieldArray(full, "items");
    CHECK(rows[0]["occurrence_id"] == jsonqt::fieldArray(independent, "items")[0]["occurrence_id"]);
    CHECK(jsonqt::qstr(rows[4], "occurrence_key") == "another" && rows[4]["added_at_ms"] == duplicate["added_at_ms"]);
    CHECK(jsonqt::qstr(rows[5], "playable") == "unplayable");
    CHECK(rows[6]["occurrence_id"] != rows[0]["occurrence_id"]);
    player.removeRows({3});
    const auto removed = session.observedDiff(store, Object::object());
    CHECK(jsonqt::fieldArray(removed, "hunks").size() == 1);
    CHECK(jsonqt::fieldArray(removed, "hunks")[0]["occurrence_id"] == rows[6]["occurrence_id"]);

    // A separate refresh can supersede the queue's cursor. Late replies
    // and account mismatches must not manufacture additions or regress it.
    const auto shortRead = store.observe(noKeys);
    CHECK(jsonqt::qstr(store.read(other), "revision") == done);
    player.appendTracks({track("same")});
    CHECK(session.appendObservedPage(store, other, revision, page,
        {QString::fromStdString(player.queue().back().queueOccurrenceId)}, {0}).isEmpty());
    CHECK(session.appendObservedPage(store, other, jsonqt::qstr(shortRead, "revision"),
        detail(Array::array({row("same", "different-account")}), false), {}, {}).isEmpty());
    CHECK(store.read(other)["latest_observation"] == shortRead["revision"]);
    CHECK(hunks(session.observedDiff(store, Object::object()), "add").empty());
    page["has_more"] = true;
    revision = session.appendObservedPage(store, other, jsonqt::qstr(shortRead, "revision"), page, {}, {});
    CHECK(!revision.isEmpty() && jsonqt::qstr(store.read(other), "revision") == done && jsonqt::intField(store.read(other, revision), "count") == 6);
    CHECK(!jsonqt::boolField(session.observedDiff(store, Object::object()), "stale"));
    auto rename = session.observedDiff(store, request(session.observedDiff(store, Object::object()), "rename", Object{{"name", "Pinned"}}));
    const auto pinned = session.observedDiff(store, request(rename, "apply", Object{{"hunk_ids", hunks(rename, "rename")}}));
    CHECK(jsonqt::boolField(pinned, "local"));
    page["items"] = Array::array({row("last", "last")});
    page["has_more"] = false;
    player.appendTracks({track("last")});
    const auto terminal = session.appendObservedPage(store, other, revision, page,
        {QString::fromStdString(player.queue().back().queueOccurrenceId)}, {0});
    CHECK(!terminal.isEmpty() && jsonqt::boolField(store.read(other, terminal), "complete"));
    CHECK(store.read(other)["revision"] == pinned["revision"] && jsonqt::qstr(store.read(other), "title") == "Pinned");
    const auto afterPage = session.observedDiff(store, Object::object());
    CHECK(!jsonqt::boolField(afterPage, "stale") && afterPage["items"] == pinned["items"] && afterPage["hunks"] == pinned["hunks"]);

    // Finite page spliced before manual enqueue additions keeps page rows linked,
    // preserves manual additions at the end of the draft, never edits upstream,
    // and survives queue save/restore intact.
    {
        auto finiteP1 = detail(Array::array({row("a", "k1"), missing, row("b", "k2")}), true);
        finiteP1["account_pin"] = "stable-finite";
        finiteP1["session"] = Object{{"extension_id", "music"}, {"connection_id", "c-fin"}, {"connection_generation", 1}};
        session.setServiceRoutingProvider([&] { return routing("c-fin", "stable-finite"); });
        const auto obs1 = store.observe(finiteP1);
        const auto finId = jsonqt::qstr(obs1, "id");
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
        const auto page2IdsStd = player.insertContinuationTracksAt(2, {makeFinTrack("c"), makeFinTrack("d")});
        QStringList page2Ids;
        for (const auto &occ : page2IdsStd) page2Ids.append(QString::fromStdString(occ));
        CHECK(page2Ids.size() == 2 && player.queue().size() == 6);
        CHECK(player.queue().at(2).title == "c" && player.queue().at(3).title == "d");
        CHECK(player.queue().at(4).title == "manual-x" && player.queue().at(5).title == "manual-y");

        auto finiteP2 = finiteP1;
        finiteP2["items"] = Array::array({row("c", "k3"), row("d", "k4")});
        finiteP2["total_count"] = 5;
        finiteP2["has_more"] = false;
        const auto obs2Rev = session.appendObservedPage(store, finId, jsonqt::qstr(obs1, "revision"),
                                                        finiteP2, page2Ids, {0, 1});
        CHECK(!obs2Rev.isEmpty());
        // Upstream observed playlist must contain ONLY provider items, never manual-x/manual-y.
        const auto upstream = store.read(finId);
        CHECK(jsonqt::qstr(upstream, "revision") == obs2Rev && jsonqt::boolField(upstream, "complete") && jsonqt::intField(upstream, "count") == 5);
        const auto diff = session.observedDiff(store, Object::object());
        CHECK(!jsonqt::boolField(diff, "stale"));
        const auto diffItems = jsonqt::fieldArray(diff, "items");
        CHECK(diffItems.size() == 7);
        CHECK(jsonqt::qstr(diffItems[0], "title") == "a");
        CHECK(jsonqt::qstr(diffItems[1], "title") == "unavailable");
        CHECK(jsonqt::qstr(diffItems[2], "title") == "b");
        CHECK(jsonqt::qstr(diffItems[3], "title") == "c");
        CHECK(jsonqt::qstr(diffItems[4], "title") == "d");
        CHECK(jsonqt::qstr(diffItems[5], "title") == "manual-x");
        CHECK(jsonqt::qstr(diffItems[6], "title") == "manual-y");
        // Only manual-x and manual-y are additions; zero false moves or removals; neither is a recommendation.
        CHECK(hunks(diff, "add").size() == 2);
        CHECK(hunks(diff, "add", true).empty());
        CHECK(hunks(diff, "move").empty());
        CHECK(hunks(diff, "remove").empty());
        // Page 2 occurrences must not be misclassified as detours or generated picks.
        for (const QString &occ : page2Ids) {
            CHECK(!session.ephemeralOccurrenceIds().contains(occ));
            CHECK(!session.generatedOccurrenceIds().contains(occ));
        }
        CHECK(!session.generatedOccurrenceIds().contains(QString::fromStdString(player.queue().at(4).queueOccurrenceId)));
        CHECK(!session.generatedOccurrenceIds().contains(QString::fromStdString(player.queue().at(5).queueOccurrenceId)));

        // Save and restore into a fresh PlayerCore + QueueSession.
        session.saveQueueState();
        PlayerCore restoredPlayer(new SilentBackend());
        QueueSession restoredSession(restoredPlayer, db, playlists, state);
        restoredSession.setServiceRoutingProvider([&] { return routing("c-fin", "stable-finite"); });
        CHECK(restoredSession.loadQueueState());
        CHECK(restoredSession.queueId() == finQueueId && restoredSession.observedId() == finId);
        CHECK(restoredPlayer.queue().size() == 6);
        CHECK(restoredPlayer.queue().at(2).title == "c" && restoredPlayer.queue().at(3).title == "d");
        CHECK(restoredPlayer.queue().at(4).title == "manual-x" && restoredPlayer.queue().at(5).title == "manual-y");
        const auto restoredDiff = restoredSession.observedDiff(store, Object::object());
        CHECK(!jsonqt::boolField(restoredDiff, "stale") && hunks(restoredDiff, "add").size() == 2);
        CHECK(hunks(restoredDiff, "move").empty() && hunks(restoredDiff, "remove").empty());
        CHECK(restoredSession.generatedOccurrenceIds().isEmpty());

        // Direct supplied-track add to an unlinked observed playlist draft (no queue row required).
        PlayerCore unlinkedPlayer(new SilentBackend());
        QueueSession unlinkedSession(unlinkedPlayer, db, playlists, state);
        unlinkedSession.setServiceRoutingProvider([&] { return routing("c-fin", "stable-finite"); });
        CHECK(unlinkedPlayer.queue().empty());
        Object directPage = detail(Array::array({row("base1", "ok1")}), false);
        directPage["item"]["source"]["key"] = "PL-DIRECT";
        directPage["total_count"] = 1;
        const auto directObs = store.observe(directPage);
        const QString directId = jsonqt::qstr(directObs, "id");
        CHECK(!directId.isEmpty());
        const auto addedNoToken = unlinkedSession.observedDiff(store, Object{
            {"id", jsonqt::jstr(directId)},
            {"action", "add"},
            {"items", Array::array({
                Object{
                    {"path", MediaRef{"music", "ext-direct-1"}.toUri()},
                    {"title", "Direct Extension Song"},
                    {"artist", "Direct Artist"},
                    {"album", "Direct Album"},
                    {"duration_ms", 198000},
                    {"extension_connection_id", "c-fin"},
                },
            })},
        });
        CHECK(!addedNoToken.contains("error"));
        CHECK(jsonqt::fieldArray(addedNoToken, "items").size() == 2);
        CHECK(jsonqt::qstr(jsonqt::fieldArray(addedNoToken, "items").at(1), "title") == "Direct Extension Song");
        CHECK(hunks(addedNoToken, "add").size() == 1);
        // Upstream observed archive stays unmodified (no automatic upstream sync).
        CHECK(jsonqt::fieldArray(store.read(directId), "items").size() == 1);
        // Stale explicit diff_token is still rejected even for direct add.
        const auto badTok = unlinkedSession.observedDiff(store, Object{
            {"id", jsonqt::jstr(directId)},
            {"action", "add"},
            {"diff_token", "wrong-token"},
            {"paths", Array::array({MediaRef{"music", "ext-direct-2"}.toUri()})},
        });
        CHECK(jsonqt::qstr(badTok, "code") == "stale-precondition");
    }
    return 0;
}

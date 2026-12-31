#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

void RuntimeIpcV2Test::umberActorsAcrossDedupExpiry()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    std::int64_t clock = 1000;
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.setClock([&] { return clock; });
    runtime.start(StoreGeneration::select());
    const auto drainRuntime = nt::makeScopeGuard([&] {
        runtime.shutdown();
        if (!nt::waitFor([&] { return runtime.isDrained(); }, 5000))
            NT_RECORD_FAILURE("Inline runtime failed to drain");
    });
    NT_TRY_VERIFY(runtime.isReady());

    JsonIpcClient first, second;
    const auto hello = [&](JsonIpcClient &client, const std::string &id) {
        if (!client.connectTo(fx.socketPath)) return false;
        const auto reply = client.request(std::string("hello"), {
            {std::string("client_id"), id}, {std::string("actor_id"), id}, {std::string("access_tier"), std::string("admin")}
        });
        return jBool(reply, std::string("ok")) && jStr(reply, std::string("actor_id")) == id;
    };
    NT_VERIFY(hello(first, std::string("muzaiten-umber-fixture-first")));
    NT_VERIFY(hello(second, std::string("muzaiten-umber-fixture-second")));
    const auto volume = [](JsonIpcClient &client, std::int64_t id, int percent) {
        return client.request(std::string("volume"), {{std::string("command_id"), id}, {std::string("percent"), percent}});
    };
    NT_VERIFY(jBool(volume(first, 100, 55), std::string("ok")));
    NT_VERIFY(jBool(volume(second, 50000, 45), std::string("ok")));
    clock += 60001;

    // The second actor's old floor really rejects a low ID.
    NT_COMPARE(jStr(volume(second, 101, 40), std::string("code")), std::string("expired"));
    const auto afterPause = volume(first, 101, 65);
    NT_VERIFY2(jBool(afterPause, std::string("ok")), std::string(jDump(afterPause, 2)).c_str());
    NT_VERIFY(!jBool(afterPause, std::string("deduplicated")));
    NT_VERIFY(jBool(volume(first, 101, 65), std::string("deduplicated")));
    NT_COMPARE(jStr(volume(first, 100, 55), std::string("code")), std::string("expired"));
}

void RuntimeIpcV2Test::repeatedCommandsRunOnce_data()
{
    nt::addRow("legacy", false);
    nt::addRow("core", true);
}

// A client that missed an answer sends the command again with the same ID.
void RuntimeIpcV2Test::repeatedCommandsRunOnce()
{
    const auto core = nt::fetch<bool>();
    RuntimeFixture fx;
    NT_VERIFY(core ? fx.seedCore() : fx.seed());
    NT_VERIFY(fx.start());
    const auto stopper = nt::makeScopeGuard([&] { fx.stop(); });

    const auto ok = [](const Json &reply) { return jBool(reply, "ok"); };
    const auto repeated = [](const Json &reply) { return jBool(reply, "ok") && jBool(reply, "deduplicated"); };
    const auto hello = [&](JsonIpcClient &client) {
        if (!client.connectTo(fx.socketPath)) return Json::object();
        return client.request("hello", {{"client_id", "script"}, {"actor_id", "script"}, {"access_tier", "admin"}});
    };
    JsonIpcClient client;
    const auto greeting = hello(client);
    NT_VERIFY(ok(greeting));
    const auto incarnation = jInt64(greeting, "incarnation");
    if (core) {
        NT_VERIFY(ok(client.request("library-scan-start")));
        NT_VERIFY(nt::waitFor([&] {
            const auto status = client.request("library-scan-status");
            return ok(status) && jBool(status, "idle") && jVal(status, "last_outcome").is_object();
        }, 15000));
    }
    NT_VERIFY(ok(client.request("subscribe", {{"domains", Json::array({"milestones"})}})));
    const auto executed = [&](std::int64_t id) {
        return nt::waitFor([&] {
            (void)client.request("runtime-info");
            return std::ranges::count_if(client.events(), [&](const Json &event) {
                return jStr(event, "stage") == "executed" && jInt64(event, "command_id") == id;
            }) == 1;
        }, 3000);
    };
    const auto playlists = [](JsonIpcClient &from) { return jArr(from.request("playlists-list"), "playlists"); };
    const auto create = [](std::int64_t id, const std::string &name) {
        return Json{{"command_id", id}, {"name", name}};
    };

    // The same connection.
    const auto first = client.request("playlist-create", create(1, "One"));
    NT_VERIFY2(ok(first), jDump(first).c_str());
    NT_COMPARE(jInt64(first, "command_id"), std::int64_t{1});
    NT_VERIFY(jHas(first, "deduplicated") && !jBool(first, "deduplicated"));
    const auto second = client.request("playlist-create", create(1, "One"));
    NT_VERIFY2(repeated(second), jDump(second).c_str());
    NT_VERIFY(jVal(first, "id") == jVal(second, "id") && jVal(first, "core_id") == jVal(second, "core_id"));
    NT_COMPARE(playlists(client).size(), std::size_t{1});
    NT_VERIFY2(executed(1), "The command was not reported as executed once");
    NT_COMPARE(jStr(client.request("playlist-create", create(1, "Other")), "code"), std::string("idempotency-conflict"));

    // The repeat arrives before the first answer.
    client.sendAsyncWithId("playlist-create", 201, create(2, "Two"));
    client.sendAsyncWithId("playlist-create", 202, create(2, "Two"));
    client.flush();
    const auto both = client.readReplies(2);
    NT_COMPARE(both.size(), std::size_t{2});
    NT_VERIFY2(ok(both[0]) && ok(both[1]), jDump(both).c_str());
    NT_VERIFY(jBool(both[0], "deduplicated") != jBool(both[1], "deduplicated"));
    NT_COMPARE(playlists(client).size(), std::size_t{2});

    const Json rating{{"command_id", 3}, {"path", fx.track1Path}, {"rating", 80}};
    const auto rated = client.request("rate", rating);
    NT_VERIFY2(ok(rated), jDump(rated).c_str());
    NT_VERIFY(repeated(client.request("rate", rating)));

    // The client goes away before it reads the answer and connects again.
    const auto list = asObj(playlists(client).at(0));
    const Json target{{"id", jVal(list, "id")}, {"core_id", jVal(list, "core_id")}};
    Json add = target;
    add["command_id"] = 4;
    add["paths"] = Json::array({fx.track1Path});
    JsonIpcClient lost;
    NT_VERIFY(ok(hello(lost)));
    lost.sendAsync("playlist-add-items", add);
    lost.flush();
    lost.close();
    JsonIpcClient back;
    NT_VERIFY(ok(hello(back)));
    NT_VERIFY(nt::waitFor([&] { return ok(back.request("playlist-add-items", add)); }, 5000));
    NT_VERIFY(repeated(back.request("playlist-add-items", add)));
    NT_COMPARE(jArr(back.request("playlist-tracks", target), "items").size(), std::size_t{1});
    back.close();

    // A restart forgets the IDs. The run that the command was meant for tells
    // the repeat from a new command.
    client.close();
    fx.stop();
    NT_VERIFY(fx.start());
    JsonIpcClient later;
    const auto restarted = hello(later);
    NT_VERIFY(ok(restarted));
    NT_VERIFY(jInt64(restarted, "incarnation") != incarnation);
    auto stale = create(1, "One");
    stale["incarnation"] = incarnation;
    NT_COMPARE(jStr(later.request("playlist-create", stale), "code"), std::string("resync-required"));
    NT_COMPARE(playlists(later).size(), std::size_t{2});
}

void RuntimeIpcV2Test::pausedExtensionQueueRecovery_data()
{
    nt::addRow("idle-helper", false);
    nt::addRow("expired-lease", true);
}

void RuntimeIpcV2Test::pausedExtensionQueueRecovery()
{
    const auto leased = nt::fetch<bool>();
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    const auto stores = StoreGeneration::select();
    ExtensionHost::Paths paths = ExtensionHost::defaultPaths(stores.profile());
    const LocalDir fixture(fx.tempDir.path());
    const auto id = std::string("fixture.ipc.paused");
    const auto media = joinPath(std::string(paths.cacheRoot), id + std::string("/stream.wav"));
    NT_VERIFY(mkpath(std::filesystem::path(media).parent_path().string()));
    const auto helper = fixture.filePath(std::string("stream.py"));
    const auto attempts = fixture.filePath(std::string("resolves.jsonl"));
    const auto authExpired = fixture.filePath(std::string("auth-expired"));
    NT_VERIFY(writeSilentWav(media, 180000));

    LocalFile script(helper);
    NT_VERIFY(script.open(OpenWriteOnly));
    const std::string program = R"PY(#!/usr/bin/python3
import json
import os
from pathlib import Path
import sys
import time

media, log, auth = map(Path, sys.argv[1:])

def send(kind, **payload):
    print(json.dumps(dict(v=1, type=kind, **payload)), flush=True)

for line in sys.stdin:
    msg = json.loads(line)
    if msg["type"] == "hello":
        send("hello", protocol_version=1, extension={"id": "fixture.ipc.paused", "version": "1.0.0"},
             capabilities=msg["granted"])
        continue
    if msg["type"] != "request":
        continue
    method, request = msg["method"], msg["id"]
    if method == "media.resolve":
        p = msg["params"]
        item, purpose = p["item"], p["purpose"]
        with log.open("a") as out:
            print(json.dumps(dict(pid=os.getpid(), item=item, purpose=purpose)), file=out)
        if auth.exists():
            send("reply", id=request, error={"code": "auth_expired"})
            continue
        ttl = 45000 if item == "one" and purpose == "play" and "occurrence" in p else 300000
        result = dict(handle=dict(url=media.as_uri(), expires_at_ms=int(time.time() * 1000) + ttl,
                                  report_context={}))
        if "occurrence" in p:
            result.update(lease={"id": "lease-%s-%s" % (os.getpid(), request)}, occurrence=p["occurrence"])
        send("reply", id=request, result=result)
    elif method == "lease.release":
        send("reply", id=request, result={})
    elif method == "lease.check":
        send("reply", id=request, error={"code": "expired"})
    elif method == "shutdown":
        send("reply", id=request, result={})
        break
)PY";
    NT_COMPARE(script.write(program), program.size());
    script.close();
    NT_VERIFY(chmodFile(helper, 0700));

    paths.manifestDirs = {fixture.filePath(std::string("manifests"))};
    paths.outboxPath = fixture.filePath(std::string("fixture-extension.sqlite"));
    NT_VERIFY(mkpath(std::string(paths.manifestDirs.front())));
    const Json manifest{
        {std::string("manifest_version"), 1}, {std::string("id"), id}, {std::string("name"), std::string("Fixture Stream")},
        {std::string("version"), std::string("1.0.0")}, {std::string("executable"), helper},
        {std::string("args"), Json::array({media, attempts, authExpired})},
        {std::string("protocol_versions"), Json::array({1})},
        {std::string("capabilities"), Json::array({std::string("media.resolve")})},
        {std::string("optional_capabilities"), Json::array({std::string("lease")})},
    };
    LocalFile manifestFile(joinPath(std::string(paths.manifestDirs.front()), id + std::string(".extension.json")));
    NT_VERIFY(manifestFile.open(OpenWriteOnly));
    NT_VERIFY(manifestFile.write(jDump(manifest, 2)) > 0);
    manifestFile.close();

    std::int64_t playbackClock = nowEpochMs();
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(stores);
    const auto drainRuntime = nt::makeScopeGuard([&] {
        runtime.shutdown();
        if (!nt::waitFor([&] { return runtime.isDrained(); }, 5000))
            NT_RECORD_FAILURE("Inline runtime failed to drain");
    });
    NT_TRY_VERIFY(runtime.isReady());
    auto *app = runtime.inlineRuntime();
    NT_VERIFY(app);
    ExtensionHost::Timing timing;
    timing.idleMs = 200;
    timing.maintenanceMs = 50;
    ExtensionHost host(std::move(paths), *app->settings(), timing);
    NT_TRY_VERIFY(host.isStorageHealthy());
    NT_VERIFY(host.setEnabled(id, true, false,
                            leased ? std::vector<std::string>{"lease"} : std::vector<std::string>{}));
    auto *player = app->player();
    player->setClock([&] { return playbackClock; });
    player->setMediaResolver(&host.resolver());
    const auto detach = nt::makeScopeGuard([&] {
        player->stop();
        player->setMediaResolver(nullptr);
        const auto drained = std::make_shared<bool>(false);
        host.shutdown(std::chrono::milliseconds(4000), [drained](bool) { *drained = true; });
        (void)nt::waitFor([&] { return *drained; }, 5000);
    });

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {{std::string("actor_id"), std::string("muzaiten-umber-fixture-queue")}}), std::string("ok")));
    const auto command = [&](const std::string &name, Json args = {}) {
        return jBool(client.request(name, args), std::string("ok"));
    };
    const auto extensionTrack = [&](const std::string &item) {
        Track track;
        track.path = MediaRef{id, item}.toUri();
        track.title = item;
        track.durationMs = 180000;
        return track;
    };
    player->resetQueue({extensionTrack(std::string("one")), extensionTrack(std::string("two")), extensionTrack(std::string("three"))});
    const auto playing = [&](int index) {
        return player->queueIndex() == index && player->backend()->state() == PlaybackBackend::State::Playing;
    };
    NT_VERIFY(command(std::string("queue-jump"), {{std::string("index"), 0}}));
    NT_TRY_VERIFY(playing(0));
    NT_VERIFY(command(std::string("seek"), {{std::string("ms"), 12000}}));
    NT_TRY_VERIFY(player->backend()->position() >= 10000);
    NT_VERIFY(command(std::string("play-pause")));
    NT_TRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Paused);

    const auto initialSource = player->activeSource();
    NT_VERIFY(initialSource.processGeneration > 0);
    if (leased) {
        NT_VERIFY(initialSource.lease.valid());
        playbackClock = initialSource.expiresAtMs + 1;
    } else {
        NT_TRY_COMPARE(host.extensions().front().state, ExtensionStatus::State::Stopped);
    }
    const auto occurrence = player->currentOccurrenceId();
    NT_VERIFY(command(std::string("play-pause")));
    NT_TRY_VERIFY(playing(0));
    NT_TRY_VERIFY(player->backend()->position() >= 10000);
    NT_COMPARE(player->currentOccurrenceId(), occurrence);
    if (leased) {
        NT_VERIFY(player->activeSource().lease.valid());
        NT_VERIFY(player->activeSource().lease.leaseId != initialSource.lease.leaseId);
    } else {
        NT_VERIFY(player->activeSource().processGeneration > initialSource.processGeneration);
    }
    LocalFile log(attempts);
    NT_VERIFY(log.open(OpenReadOnly));
    const auto resolves = log.readAll();
    NT_VERIFY(resolves.contains(leased ? std::string("revalidate") : std::string("play")));
    playbackClock = nowEpochMs();

    NT_VERIFY(command(std::string("play-pause")));
    NT_TRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Paused);
    const auto beforeNext = player->activeSource().processGeneration;
    if (!leased) NT_TRY_COMPARE(host.extensions().front().state, ExtensionStatus::State::Stopped);
    NT_VERIFY(command(std::string("next")));
    NT_TRY_VERIFY(playing(1));
    if (!leased) NT_VERIFY(player->activeSource().processGeneration > beforeNext);
    NT_VERIFY(command(std::string("prev")));
    NT_TRY_VERIFY(playing(0));
    NT_VERIFY(command(std::string("queue-jump"), {{std::string("index"), 2}}));
    NT_TRY_VERIFY(playing(2));

    if (leased) {
        NT_VERIFY(command(std::string("play-pause")));
        NT_TRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Paused);
        LocalFile expired(authExpired);
        NT_VERIFY(expired.open(OpenWriteOnly));
        expired.close();
        playbackClock = player->activeSource().expiresAtMs + 1;
        NT_VERIFY(command(std::string("play-pause")));
        NT_TRY_COMPARE(player->playbackErrorCode(), std::string("auth_expired"));
        NT_VERIFY(toLowerAscii(player->playbackErrorMessage()).find("sign in") != std::string::npos);
    }
}

void RuntimeIpcV2Test::queueAvailabilityAndPlayNext()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    const auto drainRuntime = nt::makeScopeGuard([&] {
        runtime.shutdown();
        if (!nt::waitFor([&] { return runtime.isDrained(); }, 5000))
            NT_RECORD_FAILURE("Inline runtime failed to drain");
    });
    NT_TRY_VERIFY(runtime.isReady());
    auto *player = runtime.inlineRuntime()->player();

    Track current;
    current.path = fx.track1Path;
    Track missing;
    missing.path = joinPath(fx.mediaDir, std::string("missing.wav"));
    missing.missing = true;
    Track blocked;
    blocked.path = MediaRef{"fixture.uninstalled", "recording"}.toUri();
    Track normal;
    normal.path = fx.track2Path;
    player->resetQueue({current, missing, blocked, normal}, 0, 3);

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    const auto checkSlice = [](const Json &reply) {
        NT_VERIFY(jBool(reply, std::string("ok")));
        NT_COMPARE(jInt(reply, std::string("play_next_insert_index"), -1), 3);
        const auto rows = jArr(reply, std::string("tracks"));
        NT_COMPARE(rows.size(), 3);
        const auto missingRow = asObj(rows.at(0));
        NT_VERIFY(jBool(missingRow, std::string("missing")));
        NT_COMPARE(jInt(missingRow, std::string("play_next_ordinal")), 1);
        NT_VERIFY(jVal(missingRow, std::string("route_issue")).is_null());
        const auto blockedRow = asObj(rows.at(1));
        NT_COMPARE(jBool(blockedRow, std::string("missing"), true), false);
        NT_COMPARE(jInt(blockedRow, std::string("play_next_ordinal")), 2);
        const auto issue = jObj(blockedRow, std::string("route_issue"));
        NT_VERIFY(!jStr(issue, std::string("kind")).empty());
        NT_VERIFY(!jStr(issue, std::string("message")).empty());
        const auto ordinaryRow = asObj(rows.at(2));
        NT_COMPARE(jBool(ordinaryRow, std::string("missing"), true), false);
        NT_COMPARE(jInt(ordinaryRow, std::string("play_next_ordinal"), -1), 0);
        NT_VERIFY(jVal(ordinaryRow, std::string("route_issue")).is_null());
    };

    const Json slice{{std::string("offset"), 1}, {std::string("limit"), 3}};
    checkSlice(client.request(std::string("queue-slice"), slice));
    NT_VERIFY(jBool(client.request(std::string("queue-snapshot-save-as"), {{std::string("name"), std::string("Indicator fixture")}}), std::string("ok")));
    const auto saved = jArr(client.request(std::string("queue-snapshots-list")), std::string("saved"));
    NT_VERIFY(!saved.empty());
    const std::string key = jStr(asObj(saved.front()), std::string("key"));
    NT_VERIFY(!key.empty());
    auto snapshotArgs = slice;
    snapshotArgs[std::string("key")] = key;
    checkSlice(client.request(std::string("queue-snapshot-tracks"), snapshotArgs));

    const auto basis = static_cast<std::int64_t>(player->queueRevision());
    const std::string anchor = std::string(player->queue().at(0).queueOccurrenceId);
    const std::string last = std::string(player->queue().at(3).queueOccurrenceId);
    for (const auto &command : {std::string("queue-append"), std::string("queue-insert")}) {
        const auto reply = client.request(command, {{std::string("paths"), Json::array({fx.track1Path, std::string(missing.path)})},
                                                   {std::string("destination"), 1}, {std::string("after_occurrence"), anchor},
                                                   {std::string("expected_queue_revision"), basis}});
        NT_VERIFY(!jBool(reply, std::string("ok")));
        NT_COMPARE(static_cast<std::int64_t>(player->queueRevision()), basis);
    }
    const Json paste{{std::string("paths"), Json::array({fx.track1Path, fx.track1Path})},
                            {std::string("destination"), 1}, {std::string("after_occurrence"), anchor},
                            {std::string("expected_queue_revision"), basis}};
    const auto inserted = client.request(std::string("queue-insert"), paste);
    NT_COMPARE(jInt(inserted, std::string("added")), 2);
    NT_VERIFY(player->queue().at(1).queueOccurrenceId != player->queue().at(2).queueOccurrenceId);
    const auto revision = player->queueRevision();
    NT_COMPARE(jStr(client.request(std::string("queue-insert"), paste), std::string("code")), std::string("stale-precondition"));
    NT_COMPARE(jStr(client.request(std::string("queue-move"), {{std::string("occurrences"), Json::array({last})},
                                              {std::string("after_occurrence"), anchor}, {std::string("expected_queue_revision"), basis}}), std::string("code")), std::string("stale-precondition"));
    NT_COMPARE(jStr(client.request(std::string("queue-remove"), {{std::string("occurrences"), Json::array({last})},
                                                {std::string("expected_queue_revision"), basis}}), std::string("code")), std::string("stale-precondition"));
    NT_COMPARE(player->queueRevision(), revision);
    NT_VERIFY(jBool(client.request(std::string("queue-undo")), std::string("applied")));
    checkSlice(client.request(std::string("queue-slice"), slice));
}

void RuntimeIpcV2Test::playbackSpectrum()
{
    class SpectrumBackend final : public PlaybackBackend {
    public:
        State current = State::Stopped;
        std::uint64_t attempt = 0;
        int queries = 0;
        AudioAnalysis audioAnalysis() override
        {
            ++queries;
            AudioAnalysis frame;
            frame.available = true;
            frame.sequence = 17;
            frame.bands.front() = 0.25f;
            frame.bands.back() = 0.75f;
            frame.level = 0.5f;
            frame.peak = 1;
            return frame;
        }
        void setProfile(const PlaybackProfile &) override {}
        void setTimingAttempt(std::uint64_t value) override { attempt = value; }
        void play(const std::string &) override { resume(); firstAudioRendered(attempt); }
        void prepareNext(const std::string &) override {}
        void pause() override { current = State::Paused; stateChanged(current); }
        void resume() override { current = State::Playing; stateChanged(current); }
        void stop() override { current = State::Stopped; stateChanged(current); }
        void seek(std::int64_t) override {}
        void setVolume(double) override {}
        State state() const override { return current; }
        bool hasSource() const override { return current != State::Stopped; }
        std::int64_t position() const override { return 0; }
        std::int64_t duration() const override { return 2000; }
    };

    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    auto *backend = new SpectrumBackend;
    RuntimeHost runtime(RuntimeHost::Mode::Inline, [backend] { return backend; });
    runtime.start(StoreGeneration::select());
    const auto drainRuntime = nt::makeScopeGuard([&] {
        runtime.shutdown();
        if (!nt::waitFor([&] { return runtime.isDrained(); }, 5000))
            NT_RECORD_FAILURE("Inline runtime failed to drain");
    });
    NT_TRY_VERIFY(runtime.isReady());
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    const auto hello = client.request(std::string("hello"), {{std::string("access_tier"), std::string("semantic")}});
    NT_VERIFY(jArrContains(jArr(hello, std::string("v2_capabilities")), std::string("playback-spectrum")));
    NT_VERIFY(jBool(client.request(std::string("queue-append"), {{std::string("paths"), Json::array({fx.track1Path, fx.track1Path})}}), std::string("ok")));
    NT_VERIFY(jBool(client.request(std::string("queue-jump"), {{std::string("index"), 0}}), std::string("ok")));
    auto *player = runtime.inlineRuntime()->player();
    NT_TRY_VERIFY(player->timebaseSnapshot().rate > 0);
    NT_COMPARE(muzaiten::ipc::classifyRuntimeCommand("playback-spectrum", {}),
             muzaiten::ipc::CommandCategory::SemanticRead);
    const std::string occurrence = std::string(player->currentOccurrenceId());
    const auto instance = player->playInstanceId();
    NT_COMPARE(player->queue().size(), std::size_t(2));
    NT_VERIFY(!occurrence.empty() && !instance.empty());
    const Json owner{{std::string("occurrence_id"), occurrence}, {std::string("play_instance_id"), std::string(instance)},
                            {std::string("store_generation"), jStr(hello, std::string("generation"))},
                            {std::string("incarnation"), jVal(hello, std::string("incarnation"))}};
    const auto query = [&](const Json &args) {
        return client.requestWithId(std::string("playback-spectrum"), std::string("spectrum-1"), args);
    };
    auto stale = owner;
    stale[std::string("store_generation")] = std::string("wrong-generation");
    NT_COMPARE(jStr(query(stale), std::string("code")), std::string("wrong-generation"));
    stale = owner;
    stale[std::string("not_after_ms")] = 1;
    NT_COMPARE(jStr(query(stale), std::string("code")), std::string("command-expired"));
    stale = owner;
    stale[std::string("occurrence_id")] = std::string(player->queue().at(1).queueOccurrenceId);
    NT_COMPARE(jDump(jVal(query(stale), std::string("available"))), jDump(Json(Json(false))));
    stale = owner;
    stale[std::string("play_instance_id")] = std::string("other");
    NT_COMPARE(jDump(jVal(query(stale), std::string("available"))), jDump(Json(Json(false))));
    NT_COMPARE(backend->queries, 0);

    const auto frame = query(owner);
    NT_COMPARE(jDump(jVal(frame, std::string("ok"))), jDump(Json(Json(true))));
    NT_COMPARE(jStr(frame, std::string("request_id")), std::string("spectrum-1"));
    NT_COMPARE(jDump(jVal(frame, std::string("available"))), jDump(Json(Json(true))));
    NT_COMPARE(jStr(frame, std::string("occurrence_id")), occurrence);
    NT_COMPARE(jStr(frame, std::string("play_instance_id")), instance);
    NT_COMPARE(jInt64(frame, std::string("sequence")), 17);
    const auto bands = jArr(frame, std::string("bands"));
    NT_COMPARE(bands.size(), 32);
    NT_COMPARE(asDouble(bands.front()), 0.25);
    NT_COMPARE(asDouble(bands.back()), 0.75);
    NT_COMPARE(jDouble(frame, std::string("level")), 0.5);
    NT_COMPARE(jDouble(frame, std::string("peak")), 1.0);
    NT_COMPARE(frame.size(), 9);
    NT_VERIFY(jBool(client.request(std::string("pause")), std::string("ok")));
    const auto paused = query(owner);
    NT_COMPARE(jDump(jVal(paused, std::string("available"))), jDump(Json(Json(false))));
    NT_VERIFY(!paused.contains(std::string("bands")));
    NT_COMPARE(backend->queries, 1);
}

void RuntimeIpcV2Test::occurrenceStallAndSkipNotice()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    const auto drainRuntime = nt::makeScopeGuard([&] {
        runtime.shutdown();
        if (!nt::waitFor([&] { return runtime.isDrained(); }, 5000))
            NT_RECORD_FAILURE("Inline runtime failed to drain");
    });
    NT_TRY_VERIFY(runtime.isReady());
    auto *player = runtime.inlineRuntime()->player();

    JsonIpcClient client, observer;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(observer.connectTo(fx.socketPath));
    NT_VERIFY(jBool(observer.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("playback"), std::string("notices")})},
    }), std::string("ok")));

    NT_VERIFY(jBool(client.request(std::string("queue-append"), {{std::string("paths"), Json::array({fx.track1Path, fx.track2Path, fx.track3Path})}}), std::string("ok")));
    const auto jump = [&](int index) {
        return jBool(client.request(std::string("queue-jump"), {{std::string("index"), index}}), std::string("ok"));
    };
    NT_VERIFY(jump(0));
    NT_TRY_COMPARE(player->currentTrack().path, fx.track1Path);
    const std::string occurrence = std::string(player->currentOccurrenceId());
    NT_VERIFY(!occurrence.empty());

    const auto waitForStall = [&](const std::string &id, bool stalled) {
        return observer.waitForEvent([&](const Json &event) {
            return jStr(event, std::string("event")) == std::string("playback_stall_changed")
                && jStr(event, std::string("domain")) == std::string("playback")
                && jStr(event, std::string("stalled_occurrence_id")) == id
                && jStr(event, std::string("stall_message")).empty() != stalled;
        });
    };
    player->backend()->serviceDeliveryStalled(true);
    NT_VERIFY(waitForStall(occurrence, true));
    auto status = client.request(std::string("status"));
    NT_COMPARE(jStr(status, std::string("stalled_occurrence_id")), occurrence);
    NT_VERIFY(!jStr(status, std::string("stall_message")).empty());

    NT_VERIFY(jump(0));
    NT_TRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
    NT_VERIFY(waitForStall({}, false));
    status = client.request(std::string("status"));
    NT_COMPARE(jStr(status, std::string("stalled_occurrence_id")), std::string{});
    NT_COMPARE(jStr(status, std::string("stall_message")), std::string{});
    NT_COMPARE(player->currentOccurrenceId(), occurrence);

    player->backend()->serviceDeliveryStalled(false);
    const std::string skipped = std::string(player->queue().at(1).queueOccurrenceId);
    player->setPlaybackStartPlanner([path = fx.track2Path](const Track &track) {
        if (track.path != path) return PlayerCore::PlaybackStartPlan{};
        return PlayerCore::PlaybackStartPlan{PlayerCore::PlaybackStartPlan::Action::Skip, {},
                                              "Fixture route refused this track"};
    });
    NT_VERIFY(jump(1));
    NT_VERIFY(observer.waitForEvent([&](const Json &event) {
        return jStr(event, std::string("event")) == std::string("track_skipped")
            && jStr(event, std::string("domain")) == std::string("notices")
            && jStr(event, std::string("occurrence_id")) == skipped
            && jStr(event, std::string("message")).contains("Fixture route refused this track")
            && jInt64(event, std::string("notice_id")) > 0;
    }));
    NT_TRY_COMPARE(player->currentTrack().path, fx.track3Path);
    status = client.request(std::string("status"));
    NT_COMPARE(jStr(status, std::string("stalled_occurrence_id")), std::string{});
    NT_COMPARE(jStr(status, std::string("stall_message")), std::string{});
}

void RuntimeIpcV2Test::fullV2SurfaceEndToEnd()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));

    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));

    // 1. Handshake & runtime-info
    const Json hello = client.request(std::string("hello"), {
        {std::string("client_id"), std::string("v2-test-client")},
    });
    NT_VERIFY(jBool(hello, std::string("ok")));
    NT_COMPARE(jInt(hello, std::string("protocol_version")), 2);
    NT_COMPARE(jBool(hello, std::string("multiplexed_requests")), true);
    const Json caps = jArr(hello, std::string("v2_capabilities"));
    NT_VERIFY(jArrContains(caps, std::string("library")));
    NT_VERIFY(jArrContains(caps, std::string("search")));
    NT_VERIFY(jArrContains(caps, std::string("artwork")));
    NT_VERIFY(jArrContains(caps, std::string("playlists")));
    NT_VERIFY(jArrContains(caps, std::string("files")));
    NT_VERIFY(jArrContains(caps, std::string("history")));
    NT_VERIFY(jArrContains(caps, std::string("history-local-scrobbles")));
    NT_VERIFY(jArrContains(caps, std::string("scrobble")));
    NT_VERIFY(jArrContains(caps, std::string("ratings")));
    NT_VERIFY(jArrContains(caps, std::string("extensions-catalogue")));
    NT_VERIFY(jArrContains(caps, std::string("radio")));
    NT_VERIFY(jArrContains(caps, std::string("timebase")));

    const Json info = client.request(std::string("runtime-info"));
    NT_VERIFY(jBool(info, std::string("ok")));
    NT_COMPARE(jInt(info, std::string("protocol_version")), 2);
    NT_COMPARE(jArr(info, std::string("v2_capabilities")).size(), caps.size());

    // Subscribe secondary client to v2 domains
    const Json subRep = subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({
            std::string("library"), std::string("playlists"),
            std::string("scrobble"), std::string("radio"),
            std::string("search"), std::string("artwork"),
        })},
    });
    NT_VERIFY(jBool(subRep, std::string("ok")));
    NT_VERIFY(jBool(subRep, std::string("subscribed")));

    // 2. Enriched status + queue + trackJson
    const Json enq = client.request(std::string("queue-append"), {
        {std::string("paths"), Json::array({fx.track1Path, fx.track2Path})},
    });
    NT_VERIFY(jBool(enq, std::string("ok")));

    const Json queueRep = client.request(std::string("queue"));
    NT_VERIFY(jBool(queueRep, std::string("ok")));
    const Json qTracks = jArr(queueRep, std::string("tracks"));
    NT_COMPARE(qTracks.size(), 2);
    const Json qTrack0 = asObj(qTracks.at(0));
    NT_COMPARE(jInt64(qTrack0, std::string("duration_ms")), std::int64_t{2000});
    NT_VERIFY(!jStr(qTrack0, std::string("occurrence_id")).empty());
    NT_COMPARE(jStr(qTrack0, std::string("album_artist")), std::string("Artist Alpha"));
    NT_COMPARE(jInt(qTrack0, std::string("track_number")), 1);
    NT_COMPARE(jInt(qTrack0, std::string("disc_number")), 1);
    NT_COMPARE(jStr(qTrack0, std::string("date")), std::string("2021"));
    NT_COMPARE(jStr(qTrack0, std::string("codec")), std::string("wav"));
    NT_COMPARE(jInt(qTrack0, std::string("sample_rate_hz")), 44100);
    NT_COMPARE(jInt(qTrack0, std::string("bitrate_kbps")), 1411);
    NT_COMPARE(jInt(qTrack0, std::string("bit_depth")), 16);
    NT_VERIFY(!jStr(qTrack0, std::string("artwork_key")).empty());
    NT_COMPARE(jStr(qTrack0, std::string("parent_dir")), fx.album1Dir);

    const Json statusRep = client.request(std::string("status"));
    NT_VERIFY(jBool(statusRep, std::string("ok")));
    const Json tb = jObj(statusRep, std::string("timebase"));
    NT_VERIFY(tb.contains(std::string("position_ms")));
    NT_VERIFY(tb.contains(std::string("duration_ms")));
    NT_VERIFY(tb.contains(std::string("rate")));
    NT_VERIFY(tb.contains(std::string("monotonic_at_ms")));
    NT_VERIFY(!jStr(tb, std::string("state")).empty());
    NT_VERIFY(statusRep.contains(std::string("play_next_insert_index")));
    NT_VERIFY(jVal(statusRep, std::string("queue_source")).is_object());
    NT_VERIFY(jVal(statusRep, std::string("stop_after")).is_object());
    NT_VERIFY(statusRep.contains(std::string("library_shuffle_percent")));
    NT_VERIFY(statusRep.contains(std::string("radio_shuffle_percent")));
    NT_VERIFY(statusRep.contains(std::string("can_undo")));
    NT_VERIFY(statusRep.contains(std::string("can_redo")));
    NT_VERIFY(statusRep.contains(std::string("artwork_key")));
    NT_VERIFY(statusRep.contains(std::string("artwork_path")));

    // 3. Library browse (artists, albums, tracks, track-details, roots, scan-status)
    const Json artistsRep = client.request(std::string("library-artists"), {
        {std::string("sort"), std::string("name")},
        {std::string("dir"), std::string("asc")},
        {std::string("offset"), 0},
        {std::string("limit"), 1},
    });
    NT_VERIFY(jBool(artistsRep, std::string("ok")));
    NT_COMPARE(jInt(artistsRep, std::string("total_count")), 2);
    NT_COMPARE(jArr(artistsRep, std::string("artists")).size(), 1);
    NT_VERIFY(jBool(artistsRep, std::string("has_more")));
    NT_COMPARE(jStr(asObj(jArr(artistsRep, std::string("artists")).at(0)), std::string("name")),
             std::string("Artist Alpha"));

    const Json albumsRep = client.request(std::string("library-albums"), {
        {std::string("artist"), std::string("Artist Alpha")},
    });
    NT_VERIFY(jBool(albumsRep, std::string("ok")));
    NT_COMPARE(jInt(albumsRep, std::string("total_count")), 1);
    const Json alb0 = asObj(jArr(albumsRep, std::string("albums")).at(0));
    NT_COMPARE(jStr(alb0, std::string("title")), std::string("Album One"));
    NT_COMPARE(jInt(alb0, std::string("track_count")), 2);
    NT_COMPARE(jStr(alb0, std::string("representative_dir")), fx.album1Dir);
    NT_VERIFY(!jStr(alb0, std::string("artwork_token")).empty());

    const Json tracksRep = client.request(std::string("library-tracks"), {
        {std::string("artist"), std::string("Artist Alpha")},
        {std::string("sort"), std::string("title")},
        {std::string("dir"), std::string("desc")},
    });
    NT_VERIFY(jBool(tracksRep, std::string("ok")));
    NT_COMPARE(jInt(tracksRep, std::string("total_count")), 2);
    NT_COMPARE(jStr(asObj(jArr(tracksRep, std::string("tracks")).at(0)), std::string("title")),
             std::string("Midnight Echo"));

    const Json detailsRep = client.request(std::string("library-track-details"), {
        {std::string("path"), fx.track1Path},
    });
    NT_VERIFY(jBool(detailsRep, std::string("ok")));
    NT_VERIFY(jBool(detailsRep, std::string("found")));
    NT_COMPARE(jInt(jObj(detailsRep, std::string("audio")), std::string("sample_rate_hz")), 44100);
    NT_VERIFY(jArrContains(jArr(detailsRep, "genres"), Json("Ambient")));

    const Json rootsRep = client.request(std::string("library-roots-list"));
    NT_VERIFY(jBool(rootsRep, std::string("ok")));
    NT_COMPARE(jArr(rootsRep, std::string("roots")).size(), 1);

    const Json scanStatusRep = client.request(std::string("library-scan-status"));
    NT_VERIFY(jBool(scanStatusRep, std::string("ok")));
    NT_VERIFY(scanStatusRep.contains(std::string("running")));

    // 4. Search (UTF-8 byte-offset spans, timing_us, narrowing cache hit)
    const Json searchRep = client.request(std::string("search-query"), {
        {std::string("query"), std::string("cafe")},
        {std::string("include_spans"), true},
        {std::string("query_id"), 42},
    });
    NT_VERIFY2(jBool(searchRep, std::string("ok")), std::string(jDump(searchRep)).c_str());
    NT_COMPARE(jInt64(searchRep, std::string("query_id")), std::int64_t{42});
    NT_COMPARE(jInt(searchRep, std::string("indexed_tracks")), 3);
    NT_COMPARE(jInt(searchRep, std::string("total_matches")), 1);
    const Json hit0 = asObj(jArr(searchRep, std::string("results")).at(0));
    NT_COMPARE(jStr(jObj(hit0, std::string("track")), std::string("title")),
             std::string("Café Sunrise"));
    // "Café" in UTF-8 is 5 bytes ('C', 'a', 'f', 0xC3, 0xA9), so span must be [0, 5]!
    const Json titleSpans = jArr(jObj(hit0, std::string("spans")), std::string("title"));
    NT_VERIFY(!titleSpans.empty());
    NT_COMPARE(asInt(asArr(titleSpans.at(0)).at(0)), 0);
    NT_COMPARE(asInt(asArr(titleSpans.at(0)).at(1)), 5);
    const Json timing = jObj(searchRep, std::string("timing_us"));
    NT_VERIFY(timing.contains(std::string("parse_us")));
    NT_VERIFY(timing.contains(std::string("match_us")));
    NT_VERIFY(timing.contains(std::string("spans_us")));
    NT_VERIFY(timing.contains(std::string("total_us")));
    NT_VERIFY(timing.contains(std::string("narrowing_cache_hit")));

    // include_spans=false drops only the spans; a page past the end is empty.
    const Json plainRep = client.request(std::string("search-query"), {
        {std::string("query"), std::string("cafe")},
        {std::string("include_spans"), false},
    });
    NT_VERIFY(jBool(plainRep, std::string("ok")));
    const Json plainHit = asObj(jArr(plainRep, std::string("results")).at(0));
    NT_VERIFY(!plainHit.contains(std::string("spans")));
    NT_VERIFY(jObj(plainHit, std::string("track")) == jObj(hit0, std::string("track")));
    const Json pastRep = client.request(std::string("search-query"), {
        {std::string("query"), std::string("cafe")},
        {std::string("offset"), 5},
        {std::string("limit"), 1},
    });
    NT_VERIFY(jBool(pastRep, std::string("ok")));
    NT_VERIFY(jArr(pastRep, std::string("results")).empty());
    NT_COMPARE(jInt(pastRep, std::string("total_matches")), 1);
    NT_COMPARE(jInt(pastRep, std::string("offset")), 1);
    NT_VERIFY(!jBool(pastRep, std::string("has_more")));

    // Narrowing query reuses NarrowingCache
    const Json narrowRep = client.request(std::string("search-query"), {
        {std::string("query"), std::string("cafe sun")},
    });
    NT_VERIFY(jBool(narrowRep, std::string("ok")));
    NT_COMPARE(jInt(narrowRep, std::string("total_matches")), 1);
    NT_VERIFY(jBool(jObj(narrowRep, std::string("timing_us")), std::string("narrowing_cache_hit")));

    const Json searchStatus = client.request(std::string("search-status"));
    NT_VERIFY(jBool(searchStatus, std::string("ok")));
    NT_COMPARE(jInt(searchStatus, std::string("indexed_tracks")), 3);

    // 5. Artwork (path materialization + base64 delivery + cache status)
    const Json artPathRep = client.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("local")},
        {std::string("directory"), fx.album1Dir},
        {std::string("size"), 200},
        {std::string("delivery"), std::string("path")},
    });
    NT_VERIFY2(jBool(artPathRep, std::string("ok")), std::string(jDump(artPathRep)).c_str());
    NT_VERIFY(jBool(artPathRep, std::string("hit")));
    NT_COMPARE(jStr(artPathRep, std::string("status")), std::string("ready"));
    NT_VERIFY(!jStr(artPathRep, std::string("cache_key")).empty());
    NT_COMPARE(jStr(artPathRep, std::string("content_id")).size(), 64);
    NT_COMPARE(jInt(artPathRep, std::string("tier")), 256);
    NT_COMPARE(jBool(artPathRep, std::string("opaque")), true);
    NT_VERIFY(artPathRep.contains(std::string("avg_rgb")));
    NT_COMPARE(jStr(artPathRep, std::string("mime")), std::string("image/jpeg"));
    const std::string materializedPath = jStr(artPathRep, std::string("path"));
    NT_VERIFY(nt::fileExists(materializedPath));
    NT_VERIFY(materializedPath.ends_with(std::string("-256.jpg")));
    {
        LocalFile imgFile(materializedPath);
        NT_VERIFY(imgFile.open(OpenReadOnly));
        const std::string bytes = imgFile.readAll();
        NT_VERIFY(bytes.starts_with(std::string("\xff\xd8", 2)));
        NT_VERIFY(!ArtworkCodec::decodeBytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(bytes.c_str()), static_cast<std::size_t>(bytes.size())), 256).isNull());
    }

    const Json artB64Rep = client.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("local")},
        {std::string("directory"), fx.album1Dir},
        {std::string("size"), 200},
        {std::string("delivery"), std::string("base64")},
    });
    NT_VERIFY(jBool(artB64Rep, std::string("ok")));
    NT_VERIFY(jBool(artB64Rep, std::string("hit")));
    const std::string decodedImg = base64Decode(jStr(artB64Rep, std::string("bytes_b64")));
    NT_VERIFY(decodedImg.starts_with(std::string("\xff\xd8", 2)));
    NT_VERIFY(!ArtworkCodec::decodeBytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(decodedImg.c_str()), static_cast<std::size_t>(decodedImg.size())), 256).isNull());

    const Json artCacheStatus = client.request(std::string("artwork-cache-status"));
    NT_VERIFY(jBool(artCacheStatus, std::string("ok")));
    NT_VERIFY(artCacheStatus.contains(std::string("covers")));
    NT_COMPARE(jStr(artCacheStatus, std::string("budget_mode")), std::string("auto"));
    NT_VERIFY(artCacheStatus.contains(std::string("effective_budget_bytes")));
    NT_VERIFY(artCacheStatus.contains(std::string("used_bytes")));
    NT_VERIFY(artCacheStatus.contains(std::string("entry_count")));
    NT_VERIFY(artCacheStatus.contains(std::string("auto_ceiling_bytes")));
    NT_VERIFY(artCacheStatus.contains(std::string("fixed_budget_bytes")));

    // 6. Queue extras, stop-after, shuffle-percent
    const Json playNextRep = client.request(std::string("queue-play-next"), {
        {std::string("paths"), Json::array({fx.track3Path, fx.track3Path})},
    });
    NT_VERIFY(jBool(playNextRep, std::string("ok")));
    NT_COMPARE(jInt(playNextRep, std::string("added")), 2);

    const Json dedupRep = client.request(std::string("queue-deduplicate"));
    NT_VERIFY(jBool(dedupRep, std::string("ok")));
    NT_COMPARE(jInt(dedupRep, std::string("removed")), 1);

    const Json collapseRep = client.request(std::string("queue-collapse-play-next"));
    NT_VERIFY(jBool(collapseRep, std::string("ok")));

    const Json stopAfterRep = client.request(std::string("stop-after-set"), {
        {std::string("kind"), std::string("completions")},
        {std::string("value"), 2},
    });
    NT_VERIFY(jBool(stopAfterRep, std::string("ok")));
    const Json saObj = jObj(jObj(stopAfterRep, std::string("status")), std::string("stop_after"));
    NT_VERIFY(jBool(saObj, std::string("active")));
    NT_COMPARE(jStr(saObj, std::string("kind")), std::string("completions"));
    NT_COMPARE(jInt(saObj, std::string("remaining_tracks")), 2);
    NT_VERIFY(jBool(client.request(std::string("stop-after-set"), {{std::string("kind"), std::string("none")}}), std::string("ok")));

    const Json shufflePctRep = client.request(std::string("shuffle-percent"), {
        {std::string("library_percent"), 35},
        {std::string("radio_percent"), 65},
    });
    NT_VERIFY(jBool(shufflePctRep, std::string("ok")));
    NT_COMPARE(jInt(shufflePctRep, std::string("library_shuffle_percent")), 35);
    NT_COMPARE(jInt(shufflePctRep, std::string("radio_shuffle_percent")), 65);

    // 7. Playlists & Queue Snapshots
    const Json plCreate = client.request(std::string("playlist-create"), {
        {std::string("name"), std::string("Favorites")},
        {std::string("comment"), std::string("Test list")},
        {std::string("paths"), Json::array({fx.track1Path})},
    });
    NT_VERIFY(jBool(plCreate, std::string("ok")));
    const std::int64_t plId = jInt64(plCreate, std::string("id"));
    NT_VERIFY(plId > 0);

    const Json plAdd = client.request(std::string("playlist-add-items"), {
        {std::string("id"), plId},
        {std::string("paths"), Json::array({fx.track2Path})},
    });
    NT_VERIFY(jBool(plAdd, std::string("ok")));
    NT_COMPARE(jInt(plAdd, std::string("added")), 1);

    const Json plList = client.request(std::string("playlists-list"));
    NT_VERIFY(jBool(plList, std::string("ok")));
    NT_COMPARE(jArr(plList, std::string("playlists")).size(), 1);
    NT_COMPARE(jInt(asObj(jArr(plList, std::string("playlists")).at(0)), std::string("track_count")), 2);

    const Json plTracks = client.request(std::string("playlist-tracks"), {{std::string("id"), plId}});
    NT_VERIFY(jBool(plTracks, std::string("ok")));
    NT_COMPARE(jInt(plTracks, std::string("total_count")), 2);

    const Json plRename = client.request(std::string("playlist-rename"), {
        {std::string("id"), plId},
        {std::string("name"), std::string("Renamed Favorites")},
    });
    NT_VERIFY(jBool(plRename, std::string("ok")));

    // Pin #9: spontaneous queue reports queue_is_playlist_sourced == false in status and queue.
    {
        const Json stSpont = client.request(std::string("status"));
        NT_VERIFY(jBool(stSpont, std::string("ok")));
        NT_COMPARE(jBool(stSpont, std::string("queue_is_playlist_sourced"), true), false);
        NT_COMPARE(jBool(jObj(stSpont, std::string("queue")), std::string("queue_is_playlist_sourced"), true), false);
        NT_COMPARE(jBool(jObj(stSpont, std::string("queue_source")), std::string("queue_is_playlist_sourced"), true), false);
        const Json qSpont = client.request(std::string("queue"));
        NT_VERIFY(jBool(qSpont, std::string("ok")));
        NT_COMPARE(jBool(qSpont, std::string("queue_is_playlist_sourced"), true), false);
    }

    // Save the spontaneous queue before playing the named playlist so we can restore it below.
    const Json snapSave = client.request(std::string("queue-snapshot-save-as"), {
        {std::string("name"), std::string("Saved Queue 1")},
    });
    NT_VERIFY(jBool(snapSave, std::string("ok")));
    const Json snapList = client.request(std::string("queue-snapshots-list"));
    NT_VERIFY(jBool(snapList, std::string("ok")));
    const Json savedSnaps = jArr(snapList, std::string("saved"));
    NT_VERIFY(savedSnaps.size() >= 1);
    const std::string savedSnapKey = jStr(asObj(savedSnaps.at(0)), std::string("key"));
    NT_VERIFY(!savedSnapKey.empty());

    // Pin #9: named-playlist queue reports queue_is_playlist_sourced == true in status and queue.
    {
        const Json plPlay = client.request(std::string("playlist-play"), {
            {std::string("id"), plId},
        });
        NT_VERIFY(jBool(plPlay, std::string("ok")));
        const Json stPl = client.request(std::string("status"));
        NT_VERIFY(jBool(stPl, std::string("ok")));
        NT_COMPARE(jBool(stPl, std::string("queue_is_playlist_sourced"), false), true);
        NT_COMPARE(jBool(jObj(stPl, std::string("queue")), std::string("queue_is_playlist_sourced"), false), true);
        NT_COMPARE(jBool(jObj(stPl, std::string("queue_source")), std::string("queue_is_playlist_sourced"), false), true);
        const Json qPl = client.request(std::string("queue"));
        NT_VERIFY(jBool(qPl, std::string("ok")));
        NT_COMPARE(jBool(qPl, std::string("queue_is_playlist_sourced"), false), true);
    }

    // Inspect saved snapshot tracks before restoring it.
    const Json snapTracks = client.request(std::string("queue-snapshot-tracks"), {
        {std::string("key"), savedSnapKey},
        {std::string("offset"), 0},
        {std::string("limit"), 10},
    });
    NT_VERIFY(jBool(snapTracks, std::string("ok")));
    NT_COMPARE(jStr(snapTracks, std::string("name")), std::string("Saved Queue 1"));
    NT_VERIFY(jInt(snapTracks, std::string("total_count")) >= 2);
    NT_COMPARE(jArr(snapTracks, std::string("tracks")).size(),
             jInt(snapTracks, std::string("total_count")));

    // Pin #9: restoring a Saved Queue clears playlist backing -> queue_is_playlist_sourced == false.
    {
        const Json snapRestore = client.request(std::string("queue-snapshot-restore"), {
            {std::string("key"), savedSnapKey},
        });
        NT_VERIFY(jBool(snapRestore, std::string("ok")));
        const Json stSaved = client.request(std::string("status"));
        NT_VERIFY(jBool(stSaved, std::string("ok")));
        NT_COMPARE(jBool(stSaved, std::string("queue_is_playlist_sourced"), true), false);
        NT_COMPARE(jBool(jObj(stSaved, std::string("queue")), std::string("queue_is_playlist_sourced"), true), false);
        NT_COMPARE(jBool(jObj(stSaved, std::string("queue_source")), std::string("queue_is_playlist_sourced"), true), false);
        const Json qSaved = client.request(std::string("queue"));
        NT_VERIFY(jBool(qSaved, std::string("ok")));
        NT_COMPARE(jBool(qSaved, std::string("queue_is_playlist_sourced"), true), false);
    }

    const Json plDelete = client.request(std::string("playlist-delete"), {{std::string("id"), plId}});
    NT_VERIFY(jBool(plDelete, std::string("ok")));

    // Queue autoplay and live-mirror toggles
    const Json autoplayOn = client.request(std::string("queue-set-autoplay"), {
        {std::string("enabled"), true},
    });
    NT_VERIFY(jBool(autoplayOn, std::string("ok")));
    NT_COMPARE(jBool(autoplayOn, std::string("enabled")), true);
    NT_COMPARE(jBool(jObj(autoplayOn, std::string("status")), std::string("autoplay")), true);
    NT_COMPARE(jBool(client.request(std::string("status")), std::string("autoplay")), true);

    const Json autoplayOff = client.request(std::string("queue-set-autoplay"), {
        {std::string("enabled"), false},
    });
    NT_VERIFY(jBool(autoplayOff, std::string("ok")));
    NT_COMPARE(jBool(jObj(autoplayOff, std::string("status")), std::string("autoplay")), false);

    const Json mirrorOn = client.request(std::string("queue-set-live-mirror"), {
        {std::string("enabled"), true},
    });
    NT_VERIFY(jBool(mirrorOn, std::string("ok")));
    NT_COMPARE(jBool(mirrorOn, std::string("enabled")), true);
    NT_COMPARE(jBool(jObj(jObj(mirrorOn, "status"), "queue_source"), "live_mirror"), true);
    NT_COMPARE(jBool(jObj(client.request(std::string("status")), std::string("queue_source")), std::string("live_mirror")), true);

    const Json mirrorOff = client.request(std::string("queue-set-live-mirror"), {
        {std::string("enabled"), false},
    });
    NT_VERIFY(jBool(mirrorOff, std::string("ok")));
    NT_COMPARE(jBool(jObj(jObj(mirrorOff, "status"), "queue_source"), "live_mirror"), false);

    // 8. Files (roots + library mode + system mode)
    const Json filesRoots = client.request(std::string("files-roots"));
    NT_VERIFY(jBool(filesRoots, std::string("ok")));
    NT_COMPARE(jArr(filesRoots, std::string("library_roots")).size(), 1);
    NT_VERIFY(!jStr(filesRoots, std::string("home_dir")).empty());

    const Json filesLib = client.request(std::string("files-list"), {
        {std::string("mode"), std::string("library")},
        {std::string("directory"), fx.album1Dir},
    });
    NT_VERIFY(jBool(filesLib, std::string("ok")));
    NT_COMPARE(jArr(filesLib, std::string("tracks")).size(), 2);

    const Json filesSys = client.request(std::string("files-list"), {
        {std::string("mode"), std::string("system")},
        {std::string("directory"), fx.album1Dir},
        {std::string("show_unsupported"), true},
    });
    NT_VERIFY(jBool(filesSys, std::string("ok")));
    NT_COMPARE(jArr(filesSys, std::string("tracks")).size(), 2);
    NT_VERIFY(jArr(filesSys, std::string("unsupported_files")).size() >= 1);

    for (const auto &listing : {filesLib, filesSys}) {
        const auto directories = jArr(listing, std::string("directories"));
        const auto sidecars = jArr(listing, std::string("unsupported_files"));
        const auto total = directories.size() + sidecars.size() + 2;
        std::string key;
        Json receivedDirs = Json::array(), receivedOther = Json::array(), receivedTracks = Json::array();
        for (int offset = 0; offset < total; ++offset) {
            const auto page = client.request(std::string("files-list"), {
                {std::string("mode"), jVal(listing, std::string("mode"))},
                {std::string("directory"), fx.album1Dir},
                {std::string("show_unsupported"), true},
                {std::string("page_entries"), true},
                {std::string("offset"), offset},
                {std::string("limit"), 1},
            });
            NT_VERIFY(jBool(page, std::string("ok")));
            NT_VERIFY(jBool(page, std::string("page_entries")));
            NT_COMPARE(jInt(page, std::string("offset")), offset);
            NT_COMPARE(jInt(page, std::string("total_count")), total);
            NT_COMPARE(jBool(page, std::string("has_more")), offset + 1 < total);
            if (!offset) key = jStr(page, std::string("listing_key"));
            NT_VERIFY(!key.empty());
            NT_COMPARE(jStr(page, std::string("listing_key")), key);
            for (auto row : jArr(page, std::string("directories"))) receivedDirs.push_back(row);
            for (auto row : jArr(page, std::string("unsupported_files"))) receivedOther.push_back(row);
            for (auto row : jArr(page, std::string("tracks"))) receivedTracks.push_back(row);
            NT_COMPARE(receivedDirs.size() + receivedOther.size() + receivedTracks.size(), offset + 1);
        }
        NT_COMPARE(jDump(receivedDirs), jDump(directories));
        NT_COMPARE(jDump(receivedOther), jDump(sidecars));
        NT_COMPARE(jDump(receivedTracks), jDump(jArr(listing, std::string("tracks"))));
    }

    // 9. History & Scrobblers
    const Json histList = client.request(std::string("history-list"), {
        {std::string("offset"), 0},
        {std::string("limit"), 10},
    });
    NT_VERIFY(jBool(histList, std::string("ok")));
    const int totalListens = jInt(histList, std::string("total_listens"));
    NT_VERIFY(totalListens >= 2);
    NT_COMPARE(jArr(histList, std::string("rows")).size(), totalListens);

    const Json histFiltered = client.request(std::string("history-list"), {
        {std::string("filter"), std::string("Café")},
        {std::string("offset"), 0},
        {std::string("limit"), 10},
    });
    NT_VERIFY(jBool(histFiltered, std::string("ok")));
    NT_VERIFY(jInt(histFiltered, std::string("total_listens")) >= 1);

    const Json historyDestinationPage = client.request(std::string("history-list"), {
        {std::string("destination_ids"), Json::array({
            std::string(ListenHistoryStore::LastFm), std::string("unknown-destination")})},
        {std::string("offset"), 0},
        {std::string("limit"), 1},
    });
    NT_VERIFY(jBool(historyDestinationPage, std::string("ok")));
    NT_COMPARE(jInt(historyDestinationPage, std::string("total_listens")), 1);
    const Json destinationRows = jArr(historyDestinationPage, std::string("rows"));
    NT_COMPARE(destinationRows.size(), 1);
    NT_COMPARE(jStr(jObj(asObj(destinationRows.at(0)), std::string("track")), std::string("path")), fx.track1Path);

    const Json historyUnionPage = client.request(std::string("history-list"), {
        {std::string("destination_ids"), Json::array({
            std::string(ListenHistoryStore::LastFm), std::string(ListenHistoryStore::ListenBrainz)})},
        {std::string("offset"), 1},
        {std::string("limit"), 1},
    });
    NT_VERIFY(jBool(historyUnionPage, std::string("ok")));
    NT_COMPARE(jInt(historyUnionPage, std::string("total_listens")), 2);
    NT_COMPARE(jArr(historyUnionPage, std::string("rows")), destinationRows);

    const Json histStats = client.request(std::string("history-stats"));
    NT_VERIFY(jBool(histStats, std::string("ok")));
    NT_COMPARE(jInt(histStats, std::string("total_listens")), totalListens);

    const Json scrobStatus = client.request(std::string("scrobblers-status"));
    NT_VERIFY(jBool(scrobStatus, std::string("ok")));
    NT_VERIFY(jArr(scrobStatus, std::string("destinations")).size() >= 2);
    NT_VERIFY(jVal(scrobStatus, std::string("backfill")).is_object());

    const Json setOff = client.request(std::string("scrobblers-set-offline"), {
        {std::string("offline"), true},
    });
    NT_VERIFY(jBool(setOff, std::string("ok")));
    NT_COMPARE(jBool(setOff, std::string("offline")), true);
    NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
        return jStr(ev, std::string("domain")) == std::string("scrobble");
    }));

    // 10. Rate by path, rate-album, track-flags-set + track-flags-get
    const Json rateRep = client.request(std::string("rate"), {
        {std::string("path"), fx.track1Path},
        {std::string("rating"), 80},
    });
    NT_VERIFY(jBool(rateRep, std::string("ok")));
    const Json ratedDetails = client.request(std::string("library-track-details"), {
        {std::string("path"), fx.track1Path},
    });
    NT_COMPARE(jInt(jObj(ratedDetails, std::string("rating")), std::string("effective_rating")), 80);

    const Json rateAlbRep = client.request(std::string("rate-album"), {
        {std::string("album_artist"), std::string("Artist Alpha")},
        {std::string("album_title"), std::string("Album One")},
        {std::string("rating"), 90},
    });
    NT_VERIFY(jBool(rateAlbRep, std::string("ok")));
    const Json albumsAfterRate = client.request(std::string("library-albums"), {
        {std::string("artist"), std::string("Artist Alpha")},
    });
    NT_COMPARE(jInt(asObj(jArr(albumsAfterRate, std::string("albums")).at(0)), std::string("effective_rating")), 90);

    const Json flagsSet = client.request(std::string("track-flags-set"), {
        {std::string("paths"), Json::array({fx.track1Path})},
        {std::string("flag"), std::string("never_radio")},
        {std::string("on"), true},
    });
    NT_VERIFY(jBool(flagsSet, std::string("ok")));
    const Json flagsGet = client.request(std::string("track-flags-get"), {
        {std::string("paths"), Json::array({fx.track1Path, fx.track2Path})},
    });
    NT_VERIFY(jBool(flagsGet, std::string("ok")));
    const Json flagsMap = jObj(flagsGet, std::string("flags"));
    NT_VERIFY(jBool(jObj(flagsMap, fx.track1Path), std::string("never_radio")));
    NT_VERIFY(!jBool(jObj(flagsMap, fx.track2Path), std::string("never_radio")));

    // 11. Radio status & config-set
    const Json radioStatus = client.request(std::string("radio-status"));
    NT_VERIFY(jBool(radioStatus, std::string("ok")));
    NT_COMPARE(jBool(radioStatus, std::string("active")), false);
    NT_VERIFY(!jArr(radioStatus, std::string("profiles")).empty());

    const Json radioCfg = client.request(std::string("radio-config-set"), {
        {std::string("exploration"), 55},
        {std::string("batch_size"), 20},
        {std::string("refill_threshold"), 7},
    });
    NT_VERIFY(jBool(radioCfg, std::string("ok")));
    NT_COMPARE(jInt(radioCfg, std::string("exploration")), 55);
    NT_COMPARE(jInt(radioCfg, std::string("batch_size")), 20);
    NT_COMPARE(jInt(radioCfg, std::string("refill_threshold")), 7);

    // Clean shutdown with wait: true confirms all resident subsystems drain cleanly.
    const Json shutdownRep = client.request(std::string("runtime-shutdown"), {
        {std::string("wait"), true},
    });
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    client.close();
    subscriber.close();
}

void RuntimeIpcV2Test::filesListingSnapshots()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));

    const auto list = [&](const std::string &mode, const std::string &directory, int offset, int limit,
                          const std::string &basis = {}, const std::string &ifKey = {}) {
        Json args{
            {std::string("mode"), mode},
            {std::string("directory"), directory},
            {std::string("show_unsupported"), true},
            {std::string("page_entries"), true},
            {std::string("offset"), offset},
            {std::string("limit"), limit},
        };
        if (!basis.empty()) args["basis"] = basis;
        if (!ifKey.empty()) args["if_key"] = ifKey;
        return client.request(std::string("files-list"), args);
    };

    // The parent folder reports what the catalogue holds beneath each child.
    const std::string artistDir = joinPath(fx.mediaDir, "ArtistAlpha");
    for (const std::string &mode : {std::string("system"), std::string("library")}) {
        const Json parent = list(mode, artistDir, 0, 500);
        NT_VERIFY2(jBool(parent, std::string("ok")), std::string(jDump(parent, 2)).c_str());
        const Json children = jArr(parent, std::string("directories"));
        NT_COMPARE(children.size(), 1);
        const Json child = asObj(children.at(0));
        NT_COMPARE(jStr(child, std::string("path")), fx.album1Dir);
        NT_COMPARE(jInt(child, std::string("track_count")), 2);
        NT_COMPARE(jStr(child, std::string("representative_path")), fx.track1Path);
        const Json summary = jObj(parent, std::string("summary"));
        NT_COMPARE(jInt(summary, std::string("track_count")), 0);
        NT_COMPARE(jInt(summary, std::string("dir_count")), 1);
        NT_COMPARE(jStr(summary, std::string("representative_path")), fx.track1Path);
    }

    const Json first = list("system", fx.album1Dir, 0, 1);
    NT_VERIFY2(jBool(first, std::string("ok")), std::string(jDump(first, 2)).c_str());
    const std::string key = jStr(first, std::string("listing_key"));
    const int total = jInt(first, std::string("total_count"));
    NT_VERIFY(!key.empty());
    NT_COMPARE(total, 4);
    NT_VERIFY(!jHas(first, std::string("offline")));
    const Json summary = jObj(first, std::string("summary"));
    NT_COMPARE(jInt(summary, std::string("track_count")), 2);
    NT_COMPARE(jInt(summary, std::string("other_count")), 2);
    NT_COMPARE(jInt(summary, std::string("in_library_count")), 2);
    NT_COMPARE(jInt64(summary, std::string("duration_ms")), std::int64_t{5000});
    NT_VERIFY(jInt64(summary, std::string("size_bytes")) > 0);
    NT_COMPARE(jStr(summary, std::string("title")), std::string("Album One"));
    NT_COMPARE(jStr(summary, std::string("artist")), std::string("Artist Alpha"));
    NT_COMPARE(jInt(summary, std::string("year")), 2021);
    NT_COMPARE(jStr(summary, std::string("codec")), std::string("wav"));
    NT_COMPARE(jInt(summary, std::string("sample_rate_hz")), 44100);
    NT_COMPARE(jInt(summary, std::string("bit_depth")), 16);

    // An unchanged directory answers without rows.
    const Json unchanged = list("system", fx.album1Dir, 0, 500, {}, key);
    NT_VERIFY(jBool(unchanged, std::string("ok")));
    NT_VERIFY(jBool(unchanged, std::string("unchanged")));
    NT_COMPARE(jStr(unchanged, std::string("listing_key")), key);
    NT_VERIFY(!jHas(unchanged, std::string("tracks")));

    // A held basis keeps serving the listing it names after the disk changes.
    const std::string addedPath = joinPath(fx.album1Dir, "03-added.wav");
    NT_VERIFY(writeSilentWav(addedPath, 1000));
    const Json held = list("system", fx.album1Dir, 1, 500, key);
    NT_VERIFY(jBool(held, std::string("ok")));
    NT_COMPARE(jStr(held, std::string("listing_key")), key);
    NT_COMPARE(jInt(held, std::string("total_count")), total);
    NT_VERIFY(!jHas(held, std::string("summary")));

    // A first page without a basis always reads the disk.
    const Json changed = list("system", fx.album1Dir, 0, 500, {}, key);
    NT_VERIFY(jBool(changed, std::string("ok")));
    NT_VERIFY(!jBool(changed, std::string("unchanged")));
    const std::string changedKey = jStr(changed, std::string("listing_key"));
    NT_VERIFY(changedKey != key);
    NT_COMPARE(jInt(changed, std::string("total_count")), total + 1);
    const Json tracks = jArr(changed, std::string("tracks"));
    NT_COMPARE(tracks.size(), 3);
    NT_VERIFY(jBool(asObj(tracks.at(0)), std::string("in_library")));
    NT_VERIFY(asObj(tracks.at(0)).at("file_size").get<std::int64_t>() > 0);
    NT_COMPARE(jStr(asObj(tracks.at(2)), std::string("path")), addedPath);
    NT_VERIFY(jHas(asObj(tracks.at(2)), std::string("in_library")));
    NT_VERIFY(!jBool(asObj(tracks.at(2)), std::string("in_library")));
    NT_COMPARE(jInt(jObj(changed, std::string("summary")), std::string("in_library_count")), 2);

    // A basis that is no longer held returns the current listing and its key.
    const Json expired = list("system", fx.album1Dir, 1, 500, key);
    NT_VERIFY(jBool(expired, std::string("ok")));
    NT_COMPARE(jStr(expired, std::string("listing_key")), changedKey);

    // The key covers sizes, not only membership.
    NT_VERIFY(nt::writeFile(fx.unsupportedPath, "longer liner notes\n"));
    const Json resized = list("system", fx.album1Dir, 0, 500, {}, changedKey);
    NT_VERIFY(!jBool(resized, std::string("unchanged")));
    NT_COMPARE(jInt(resized, std::string("total_count")), total + 1);
    NT_VERIFY(jStr(resized, std::string("listing_key")) != changedKey);

    // Another recording put in a scanned file's place does not take over its tags.
    const std::string scannedPath = jStr(asObj(tracks.at(0)), std::string("path"));
    const std::string scannedTitle = jStr(asObj(tracks.at(0)), std::string("title"));
    NT_COMPARE(scannedPath, fx.track1Path);
    NT_COMPARE(scannedTitle, std::string("Café Sunrise"));
    NT_VERIFY(writeSilentWav(fx.track1Path, 3000));
    const Json replaced = asObj(jArr(list("system", fx.album1Dir, 0, 500), std::string("tracks")).at(0));
    NT_COMPARE(jStr(replaced, std::string("path")), fx.track1Path);
    NT_VERIFY(jStr(replaced, std::string("title")) != scannedTitle);
    NT_VERIFY(jBool(replaced, std::string("in_library")));

    // A directory that exists but cannot be listed is not reported as empty.
    const std::string locked = joinPath(fx.mediaDir, "Locked");
    std::filesystem::create_directory(locked);
    NT_VERIFY(writeSilentWav(joinPath(locked, "hidden.wav"), 1000));
    for (const auto mode : {std::filesystem::perms::none, std::filesystem::perms::owner_read}) {
        std::filesystem::permissions(locked, mode);
        const Json unreadable = list("system", locked, 0, 500);
        std::filesystem::permissions(locked, std::filesystem::perms::owner_all);
        NT_VERIFY(!jBool(unreadable, std::string("ok")));
        NT_COMPARE(jStr(unreadable, std::string("code")), std::string("unreadable"));
    }

    // An unreadable directory falls back to its catalogue rows.
    std::filesystem::rename(fx.album2Dir, fx.album2Dir + "-away");
    const Json offline = list("system", fx.album2Dir, 0, 500);
    NT_VERIFY2(jBool(offline, std::string("ok")), std::string(jDump(offline, 2)).c_str());
    NT_VERIFY(jBool(offline, std::string("offline")));
    NT_COMPARE(jArr(offline, std::string("tracks")).size(), 1);
    NT_COMPARE(jStr(asObj(jArr(offline, std::string("tracks")).at(0)), std::string("path")), fx.track3Path);

    const Json missing = list("system", joinPath(fx.mediaDir, "Nowhere"), 0, 500);
    NT_VERIFY(!jBool(missing, std::string("ok")));
    NT_COMPARE(jStr(missing, std::string("code")), std::string("not-found"));
}

void RuntimeIpcV2Test::filesListingFromCoreCatalogue()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seedCore(true), "Failed to publish isolated Core selection");
    NT_VERIFY2(fx.start(true), std::string(std::string(fx.process.readAllStandardError())).c_str());
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const auto status = client.request(std::string("library-scan-status"));
        return jBool(status, std::string("ok"))
            && !jBool(status, std::string("running"))
            && jVal(status, std::string("last_outcome")).is_object();
    }, 15000));

    const auto list = [&](const std::string &directory) {
        return client.request(std::string("files-list"), {
            {std::string("mode"), std::string("system")},
            {std::string("directory"), directory},
            {std::string("page_entries"), true},
        });
    };
    const Json parent = list(joinPath(fx.mediaDir, "ArtistAlpha"));
    NT_VERIFY2(jBool(parent, std::string("ok")), std::string(jDump(parent, 2)).c_str());
    const Json child = asObj(jArr(parent, std::string("directories")).at(0));
    NT_COMPARE(jInt(child, std::string("track_count")), 2);
    NT_COMPARE(jStr(child, std::string("representative_path")), fx.track1Path);

    const auto verifyAlbum = [&](const Json &album) {
        NT_VERIFY2(jBool(album, std::string("ok")), std::string(jDump(album, 2)).c_str());
        const Json tracks = jArr(album, std::string("tracks"));
        NT_COMPARE(tracks.size(), 2);
        NT_COMPARE(jStr(asObj(tracks.at(0)), std::string("title")), std::string("Aurora"));
        NT_VERIFY(jBool(asObj(tracks.at(0)), std::string("in_library")));
        NT_COMPARE(jStr(jObj(album, std::string("summary")), std::string("title")), std::string("Album One"));
    };
    const Json onDisk = list(fx.album1Dir);
    verifyAlbum(onDisk);
    NT_VERIFY(!jHas(onDisk, std::string("offline")));

    // A write of the same size within the second of the last scan still counts as a change.
    struct stat info{};
    NT_COMPARE(::lstat(fx.track1Path.c_str(), &info), 0);
    const timespec scanned = info.st_mtim;
    timespec times[2]{scanned, scanned};
    times[1].tv_nsec = scanned.tv_nsec == 5 ? 6 : 5;
    NT_COMPARE(::utimensat(AT_FDCWD, fx.track1Path.c_str(), times, 0), 0);
    const Json rewritten = asObj(jArr(list(fx.album1Dir), std::string("tracks")).at(0));
    NT_COMPARE(jStr(rewritten, std::string("path")), fx.track1Path);
    NT_VERIFY(jStr(rewritten, std::string("title")) != std::string("Aurora"));
    NT_VERIFY(jBool(rewritten, std::string("in_library")));
    times[1] = scanned;
    NT_COMPARE(::utimensat(AT_FDCWD, fx.track1Path.c_str(), times, 0), 0);
    verifyAlbum(list(fx.album1Dir));

    // The catalogue rows survive storage that has gone away.
    std::filesystem::rename(fx.album1Dir, fx.album1Dir + "-away");
    const Json offline = list(fx.album1Dir);
    verifyAlbum(offline);
    NT_VERIFY(jBool(offline, std::string("offline")));
}

void RuntimeIpcV2Test::selectedCoreGenerationLibraryAndPlayback()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seedCore(true), "Failed to publish isolated Core selection");
    NT_VERIFY2(fx.start(true), std::string(std::string(fx.process.readAllStandardError())).c_str());

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    const Json hello = client.requestWithId(std::string("hello"), std::string("selected-core"));
    NT_VERIFY(jBool(hello, std::string("ok")));
    NT_COMPARE(jInt(hello, std::string("protocol_version")), 2);
    NT_COMPARE(jStr(hello, std::string("generation")), fx.coreGeneration);

    NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const auto status = client.request(std::string("library-scan-status"));
        return jBool(status, std::string("ok"))
            && !jBool(status, std::string("running"))
            && jVal(status, std::string("last_outcome")).is_object();
    }, 15000));

    const auto tracks = client.requestWithId(std::string("library-tracks"), std::string("core-tracks"), {
        {std::string("store_generation"), fx.coreGeneration},
        {std::string("artist"), std::string("Artist Alpha")},
        {std::string("albums"), Json::array({std::string("Album One")})},
    });
    NT_VERIFY2(jBool(tracks, std::string("ok")), std::string(jDump(tracks, 2)).c_str());
    NT_COMPARE(jStr(tracks, std::string("request_id")), std::string("core-tracks"));
    const auto rows = jArr(tracks, std::string("tracks"));
    NT_COMPARE(rows.size(), 2);
    NT_COMPARE(jStr(asObj(rows.at(0)), std::string("path")), fx.track1Path);
    NT_COMPARE(jStr(asObj(rows.at(0)), std::string("title")), std::string("Aurora"));
    const auto source = asObj(rows.at(1));
    NT_VERIFY(!jStr(source, std::string("source_file")).empty());
    NT_VERIFY(!jStr(source, std::string("source_album")).empty());
    NT_VERIFY(!jStr(source, std::string("source_track")).empty());
    const auto located = client.request(std::string("library-tracks"), {
        {std::string("source_file"), jVal(source, std::string("source_file"))},
        {std::string("limit"), 2},
    });
    NT_COMPARE(jInt(located, std::string("total_count")), 1);
    const auto match = asObj(jArr(located, std::string("tracks")).at(0));
    NT_COMPARE(jDump(jVal(match, std::string("source_album"))), jDump(Json(jVal(source, std::string("source_album")))));
    NT_COMPARE(jDump(jVal(match, std::string("source_track"))), jDump(Json(jVal(source, std::string("source_track")))));

    NT_VERIFY(jBool(client.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("playback")})},
    }), std::string("subscribed")));
    NT_VERIFY(jBool(client.request(std::string("queue-replace"), {
        {std::string("paths"), Json::array({fx.track1Path, fx.track2Path})},
        {std::string("index"), 0},
        {std::string("play"), false},
    }), std::string("ok")));
    client.clearEvents();
    NT_VERIFY(jBool(client.request(std::string("queue-jump"), {
        {std::string("index"), 1},
    }), std::string("ok")));
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        const auto status = jObj(ev, std::string("status"));
        return jStr(ev, std::string("domain")) == std::string("playback")
            && jStr(jObj(status, std::string("file")), std::string("path")) == fx.track2Path
            && jVal(jObj(status, std::string("track")), std::string("title")) == std::string("Borealis");
    }));
    const auto status = client.requestWithId(std::string("status"), std::string("core-playback"), {
        {std::string("store_generation"), fx.coreGeneration},
    });
    NT_VERIFY(jBool(status, std::string("ok")));
    NT_COMPARE(jStr(status, std::string("request_id")), std::string("core-playback"));
    NT_COMPARE(jStr(jObj(status, std::string("file")), std::string("path")), fx.track2Path);
    NT_COMPARE(jStr(jObj(status, std::string("track")), std::string("title")),
             std::string("Borealis"));
    const auto queue = jArr(client.request(std::string("queue")), std::string("tracks"));
    NT_COMPARE(queue.size(), 2);
    const auto playing = jObj(status, std::string("track"));
    NT_VERIFY(!jStr(playing, std::string("occurrence_id")).empty());
    NT_COMPARE(jDump(jVal(playing, std::string("occurrence_id"))), jDump(Json(jVal(asObj(queue.at(1)), std::string("occurrence_id")))));
    for (const auto &field : {std::string("source_file"), std::string("source_version")}) {
        NT_COMPARE(jDump(jVal(playing, field)), jDump(Json(jVal(source, field))));
        NT_COMPARE(jDump(jVal(asObj(queue.at(0)), field)), jDump(Json(jVal(asObj(rows.at(0)), field))));
        NT_COMPARE(jDump(jVal(asObj(queue.at(1)), field)), jDump(Json(jVal(source, field))));
    }
    // Use the same optional release filter as the desktop for each playback and queue source.
    for (const auto &target : {playing, asObj(queue.at(0))}) {
        const auto file = jVal(target, std::string("source_file"));
        const auto album = jVal(target, std::string("source_album"));
        NT_VERIFY(!asStr(file).empty());
        NT_VERIFY(album != file);
        const auto result = client.request(std::string("library-tracks"), {
            {std::string("source_file"), file},
            {std::string("albums"), album.is_null() ? Json::array() : Json::array({album})},
            {std::string("limit"), 2},
        });
        NT_COMPARE(jInt(result, std::string("total_count")), 1);
        const auto hit = asObj(jArr(result, std::string("tracks")).at(0));
        NT_COMPARE(jDump(jVal(hit, std::string("source_file"))), jDump(Json(file)));
        NT_COMPARE(jDump(jVal(hit, std::string("source_version"))), jDump(Json(jVal(target, std::string("source_version")))));
        NT_VERIFY(!jStr(hit, std::string("source_album")).empty());
        if (!album.is_null()) {
            NT_COMPARE(jDump(jVal(hit, std::string("source_album"))), jDump(Json(album)));
            NT_COMPARE(jDump(jVal(hit, std::string("source_track"))), jDump(Json(jVal(target, std::string("source_track")))));
        }
    }
    NT_COMPARE(jInt64(jObj(status, std::string("timebase")), std::string("duration_ms")),
             std::int64_t{1800});
}

void RuntimeIpcV2Test::libraryProjectionAcrossRestarts()
{
    using muzaiten::projections::CatalogueSnapshot;
    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(true));
    // Exercise scanner evidence, real files, shared releases, long titles and
    // track credits distinct from album credits. Keep the routine sample small.
    const int count = std::stoi(envStr("MUZAITEN_LIBRARY_SCALE", "56"));
    NT_VERIFY(count > 0 && count <= 100000);
    const int waitMs = count > 1000 ? 900000 : 15000;
    for (int i = 0; i < count; ++i) {
        const int album = i / 14;
        const auto path = joinPath(fx.mediaDir, ("Set" + std::to_string(album) + "/" + std::to_string(i) + ".wav"));
        const auto title = leftJustified("Variation " + std::to_string(i) + " for piano and strings", i % 1000 == 0 ? 389 : 33, 'x');
        const auto artist = ("Studio soloist " + std::to_string(i % std::max(1, count * 8 / 100)));
        const auto ensemble = ("Chamber ensemble " + std::to_string(album % std::max(1, count / 40)));
        const auto release = ("Concert recordings, volume " + std::to_string(album));
        const auto number = std::to_string(i % 14 + 1);
        NT_VERIFY(writeTaggedWav(path, title.c_str(), artist.c_str(), ensemble.c_str(),
            release.c_str(), "2024", number.c_str(), 500 + i / 250, std::uint8_t(1 + i % 250),
            "Chamber", "Studio Composer", i));
    }
    const auto index = joinPath(fx.stateRoot, ("cache/projections/catalogue-" + fx.coreGeneration + ".idx"));
    std::string stamp;
    Json expected = Json::array();
    for (int pass = 0; pass < 3; ++pass) {
        if (pass == 1) {
            NT_VERIFY(writeTaggedWav(joinPath(fx.album1Dir, std::string("new.wav")),
                "Aardvark", "Artist Alpha", "Artist Alpha", "Album One", "2020", "3", 990, 0x72));
        }
        ElapsedTimer timer;
        timer.start();
        NT_VERIFY(fx.start(true));
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(jBool(client.request(std::string("hello")), std::string("ok")));
        if (pass < 2) {
            NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
            NT_VERIFY(nt::waitFor([&] {
                const auto status = client.request(std::string("library-scan-status"));
                return !jBool(status, std::string("running"))
                    && jVal(status, std::string("last_outcome")).is_object();
            }, waitMs));
            timer.restart();
        }
        const int total = count + (pass == 0 ? 4 : 5);
        // Artists can be requested first by a restored panel.
        NT_VERIFY(jBool(client.request(std::string("library-artists"), {}, waitMs), std::string("ok")));
        const auto reply = client.request(std::string("library-tracks"), {
            {std::string("sort"), std::string("title")}, {std::string("dir"), std::string("asc")},
            {std::string("offset"), 0}, {std::string("limit"), 4}}, waitMs);
        NT_COMPARE(jInt(reply, std::string("total_count")), total);
        const auto page = jArr(reply, std::string("tracks"));
        NT_COMPARE(page.size(), 4);
        NT_COMPARE(jStr(asObj(page.front()), std::string("title")),
                 pass == 0 ? std::string("Aurora") : std::string("Aardvark"));
        if (pass == 1) expected = page;
        if (pass == 2) NT_COMPARE(page, expected);
        if (pass == 2) {
            // Every fixture filename ends in .wav, so the filter keeps all rows
            // while asking for an order that no earlier page has prepared.
            const auto read = [&](const char *filter, int offset, int limit) {
                return jArr(client.request(std::string("library-tracks"), {
                    {std::string("sort"), std::string("title")}, {std::string("dir"), std::string("asc")},
                    {std::string("filter"), std::string(filter)},
                    {std::string("offset"), offset}, {std::string("limit"), limit}}, waitMs), std::string("tracks"));
            };
            const int span = std::min(total, 12);
            const auto whole = read(".wav", 0, span);
            NT_COMPARE(static_cast<int>(whole.size()), span);
            for (const int start : {4, 0, 8, 4}) {
                if (start >= span) continue;
                const auto part = read("", start, std::min(4, span - start));
                NT_COMPARE(static_cast<int>(part.size()), std::min(4, span - start));
                for (std::size_t i = 0; i < part.size(); ++i)
                    NT_COMPARE(part.at(i), whole.at(static_cast<std::size_t>(start) + i));
            }
        }
        const auto elapsed = timer.elapsed();
        NT_VERIFY2(nt::waitFor([&] {
            const auto snap = CatalogueSnapshot::open(index);
            return snap && snap->hasBrowseSection() && snap->trackCount() == static_cast<std::size_t>(total);
        }, waitMs), "Browsing alone must maintain a reusable index");
        const auto snapshot = CatalogueSnapshot::open(index);
        NT_VERIFY(snapshot);
        NT_VERIFY(snapshot->coreGeneration() == fx.coreGeneration);
        if (pass > 0) NT_COMPARE(snapshot->stamp() == stamp, pass == 2);
        stamp = snapshot->stamp();
        (void)client.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
        client.close();
        NT_VERIFY(fx.process.waitForFinished(10000) || !fx.process.isRunning());
        NT_COMPARE(fx.process.exitCode(), 0);
    }
}

void RuntimeIpcV2Test::coreGenerationEndToEndAndPipelinedReads()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seedCore(), "Failed to seed isolated Core generation profile");
    NT_VERIFY2(fx.start(), "Failed to start isolated Core muzaiten-runtime");

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));

    const Json hello = client.request(std::string("hello"), {
        {std::string("client_id"), std::string("v2-core-test")},
    });
    NT_VERIFY(jBool(hello, std::string("ok")));

    // Scan the 4 tagged WAV tracks into the Core store.
    const Json scanStart = client.request(std::string("library-scan-start"));
    NT_VERIFY2(jBool(scanStart, std::string("ok")),
             std::string(jDump(scanStart)).c_str());

    const bool scanDone = nt::waitFor([&] {
        const Json st = client.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok"))
            && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object();
    }, 15000);
    NT_VERIFY2(scanDone, "Core library scan did not finish in time");

    // Verify Core browse BEFORE catalogue.idx exists (heap BrowseIndex sliced fallback).
    {
        const Json artistsRep = client.request(std::string("library-artists"));
        NT_VERIFY2(jBool(artistsRep, std::string("ok")),
                 std::string(jDump(artistsRep)).c_str());
        NT_COMPARE(jInt(artistsRep, std::string("total_count")), 2);

        const Json albumsRep = client.request(std::string("library-albums"), {
            {std::string("artist"), std::string{}},
            {std::string("sort"), std::string("title")},
            {std::string("dir"), std::string("asc")},
            {std::string("offset"), 0},
            {std::string("limit"), 10},
        });
        NT_VERIFY2(jBool(albumsRep, std::string("ok")),
                 std::string(jDump(albumsRep)).c_str());
        NT_COMPARE(jInt(albumsRep, std::string("total_count")), 2);
        NT_COMPARE(jArr(albumsRep, std::string("albums")).size(), 2);

        const Json tracksRep = client.request(std::string("library-tracks"), {
            {std::string("artist"), std::string{}},
            {std::string("sort"), std::string("title")},
            {std::string("dir"), std::string("asc")},
            {std::string("offset"), 1},
            {std::string("limit"), 2},
        });
        NT_VERIFY2(jBool(tracksRep, std::string("ok")),
                 std::string(jDump(tracksRep)).c_str());
        NT_COMPARE(jInt(tracksRep, std::string("total_count")), 4);
        NT_COMPARE(jInt(tracksRep, std::string("offset")), 1);
        NT_COMPARE(jArr(tracksRep, std::string("tracks")).size(), 2);
        NT_VERIFY(jBool(tracksRep, std::string("has_more")));
        NT_COMPARE(jStr(asObj(jArr(tracksRep, std::string("tracks")).at(0)), std::string("title")),
                 std::string("Borealis"));
        NT_COMPARE(jStr(asObj(jArr(tracksRep, std::string("tracks")).at(1)), std::string("title")),
                 std::string("Cobalt"));
    }

    // Create a Core playlist with 2 tracks.
    const Json plCreate = client.request(std::string("playlist-create"), {
        {std::string("name"), std::string("Core Favorites")},
        {std::string("comment"), std::string("Core test playlist")},
        {std::string("paths"), Json::array({fx.track1Path, fx.track3Path})},
    });
    NT_VERIFY2(jBool(plCreate, std::string("ok")),
             std::string(jDump(plCreate)).c_str());
    NT_VERIFY(jBool(plCreate, std::string("is_core")));
    const std::string plCoreId = jStr(plCreate, std::string("core_id"));
    NT_VERIFY(!plCoreId.empty());

    // Trigger SearchWorker to compile the mapped catalogue-<gen>.idx projection.
    const Json searchRep = client.request(std::string("search-query"), {
        {std::string("query"), std::string("aurora")},
    }, 15000);
    NT_VERIFY2(jBool(searchRep, std::string("ok")),
             std::string(jDump(searchRep)).c_str());
    NT_COMPARE(jInt(searchRep, std::string("indexed_tracks")), 4);

    const std::string projectionPath = joinPath(joinPath(fx.stateRoot, std::string("cache/projections")), ("catalogue-" + fx.coreGeneration + ".idx"));
    NT_VERIFY2(nt::fileExists(projectionPath), std::string(("Expected projection file at " + projectionPath)).c_str());

    // Verify zero-copy mappedBrowse path for all-artists albums, tracks (filtered/sorted/sliced),
    // and playlists-list (includeItems=false).
    {
        const Json albumsAll = client.request(std::string("library-albums"), {
            {std::string("artist"), std::string{}},
            {std::string("sort"), std::string("title")},
            {std::string("dir"), std::string("desc")},
            {std::string("offset"), 0},
            {std::string("limit"), 1},
        });
        NT_VERIFY2(jBool(albumsAll, std::string("ok")),
                 std::string(jDump(albumsAll)).c_str());
        NT_COMPARE(jInt(albumsAll, std::string("total_count")), 2);
        NT_COMPARE(jArr(albumsAll, std::string("albums")).size(), 1);
        NT_VERIFY(jBool(albumsAll, std::string("has_more")));
        NT_COMPARE(jStr(asObj(jArr(albumsAll, std::string("albums")).at(0)), std::string("title")),
                 std::string("Album Two"));

        const Json tracksSliced = client.request(std::string("library-tracks"), {
            {std::string("artist"), std::string{}},
            {std::string("sort"), std::string("title")},
            {std::string("dir"), std::string("desc")},
            {std::string("offset"), 1},
            {std::string("limit"), 2},
        });
        NT_VERIFY2(jBool(tracksSliced, std::string("ok")),
                 std::string(jDump(tracksSliced)).c_str());
        NT_COMPARE(jInt(tracksSliced, std::string("total_count")), 4);
        NT_COMPARE(jArr(tracksSliced, std::string("tracks")).size(), 2);
        NT_VERIFY(jBool(tracksSliced, std::string("has_more")));
        NT_COMPARE(jStr(asObj(jArr(tracksSliced, std::string("tracks")).at(0)), std::string("title")),
                 std::string("Cobalt"));
        NT_COMPARE(jStr(asObj(jArr(tracksSliced, std::string("tracks")).at(1)), std::string("title")),
                 std::string("Borealis"));

        const Json tracksFiltered = client.request(std::string("library-tracks"), {
            {std::string("artist"), std::string{}},
            {std::string("filter"), std::string("beta")},
            {std::string("offset"), 0},
            {std::string("limit"), 10},
        });
        NT_VERIFY(jBool(tracksFiltered, std::string("ok")));
        NT_COMPARE(jInt(tracksFiltered, std::string("total_count")), 2);
        NT_COMPARE(jArr(tracksFiltered, std::string("tracks")).size(), 2);

        const Json plList = client.request(std::string("playlists-list"));
        NT_VERIFY2(jBool(plList, std::string("ok")),
                 std::string(jDump(plList)).c_str());
        const Json pls = jArr(plList, std::string("playlists"));
        NT_COMPARE(pls.size(), 1);
        NT_COMPARE(jStr(asObj(pls.at(0)), std::string("core_id")), plCoreId);
        NT_COMPARE(jInt(asObj(pls.at(0)), std::string("track_count")), 2);
        NT_VERIFY(jBool(asObj(pls.at(0)), std::string("is_core")));

        // limit: 0 must return ALL rows cleanly on mappedBrowse too.
        const Json allAlbums = client.request(std::string("library-albums"), {
            {std::string("artist"), std::string{}},
            {std::string("offset"), 0},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allAlbums, std::string("ok")));
        NT_COMPARE(jInt(allAlbums, std::string("total_count")), 2);
        NT_COMPARE(jArr(allAlbums, std::string("albums")).size(), 2);
        NT_COMPARE(jBool(allAlbums, std::string("has_more")), false);

        const Json allTracks = client.request(std::string("library-tracks"), {
            {std::string("artist"), std::string{}},
            {std::string("offset"), 0},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allTracks, std::string("ok")));
        NT_COMPARE(jInt(allTracks, std::string("total_count")), 4);
        NT_COMPARE(jArr(allTracks, std::string("tracks")).size(), 4);
        NT_COMPARE(jBool(allTracks, std::string("has_more")), false);
    }

    // Concurrent pipelined v2 reads sent back-to-back without waiting between sends:
    // verify ALL 5 replies succeed with zero cross-RPC cancellation.
    {
        client.sendAsync(std::string("library-artists"));
        client.sendAsync(std::string("library-albums"), {{std::string("artist"), std::string{}}, {std::string("limit"), 50}});
        client.sendAsync(std::string("library-tracks"), {{std::string("artist"), std::string{}}, {std::string("offset"), 0}, {std::string("limit"), 50}});
        client.sendAsync(std::string("playlists-list"));
        client.sendAsync(std::string("scrobblers-status"));
        client.flush();

        const std::vector<Json> replies = client.readReplies(5, 15000);
        NT_COMPARE(replies.size(), 5);
        bool sawArtists = false, sawAlbums = false, sawTracks = false, sawPlaylists = false, sawScrobblers = false;
        for (const Json &rep : replies) {
            NT_VERIFY2(jBool(rep, std::string("ok")),
                     std::string(jDump(rep)).c_str());
            if (rep.contains(std::string("artists"))) {
                sawArtists = true;
                NT_COMPARE(jInt(rep, std::string("total_count")), 2);
            } else if (rep.contains(std::string("albums"))) {
                sawAlbums = true;
                NT_COMPARE(jInt(rep, std::string("total_count")), 2);
            } else if (rep.contains(std::string("tracks"))) {
                sawTracks = true;
                NT_COMPARE(jInt(rep, std::string("total_count")), 4);
            } else if (rep.contains(std::string("playlists"))) {
                sawPlaylists = true;
                NT_COMPARE(jArr(rep, std::string("playlists")).size(), 1);
            } else if (rep.contains(std::string("destinations"))) {
                sawScrobblers = true;
            }
        }
        NT_VERIFY(sawArtists && sawAlbums && sawTracks && sawPlaylists && sawScrobblers);
    }

    // Auto-saved queue snapshots: queue 2 tracks at index 1, then replace via playlist-play
    // so Core captures an unnamed auto-saved backlog snapshot.
    {
        const Json repQueue = client.request(std::string("queue-replace"), {
            {std::string("paths"), Json::array({fx.track2Path, fx.track4Path})},
            {std::string("index"), 1},
            {std::string("play"), false},
        });
        NT_VERIFY2(jBool(repQueue, std::string("ok")),
                 std::string(jDump(repQueue)).c_str());

        const Json plPlay = client.request(std::string("playlist-play"), {
            {std::string("core_id"), plCoreId},
            {std::string("index"), 0},
        });
        NT_VERIFY2(jBool(plPlay, std::string("ok")),
                 std::string(jDump(plPlay)).c_str());

        Json autoSnap = Json::object();
        const bool gotAutoSnap = nt::waitFor([&] {
            const Json list = client.request(std::string("queue-snapshots-list"));
            if (!jBool(list, std::string("ok"))) return false;
            const Json backlog = jArr(list, std::string("backlog"));
            if (backlog.empty()) return false;
            autoSnap = asObj(backlog.at(0));
            return true;
        }, 10000);
        NT_VERIFY2(gotAutoSnap, "Expected unnamed auto-saved queue snapshot in Core backlog");
        NT_VERIFY(!trimCopy(jStr(autoSnap, "name")).empty());
        NT_VERIFY(jStr(autoSnap, std::string("name")).starts_with(std::string("Saved queue")));
        NT_COMPARE(jInt(autoSnap, std::string("current_index")), 1);
        NT_COMPARE(jInt(autoSnap, std::string("track_count")), 2);

        const std::string snapKey = jStr(autoSnap, std::string("key"));
        NT_VERIFY(!snapKey.empty());
        const Json tracksRep = client.request(std::string("queue-snapshot-tracks"), {
            {std::string("key"), snapKey},
            {std::string("offset"), 0},
            {std::string("limit"), 10},
        });
        NT_VERIFY2(jBool(tracksRep, std::string("ok")),
                 std::string(jDump(tracksRep)).c_str());
        NT_COMPARE(jInt(tracksRep, std::string("total_count")), 2);
        NT_COMPARE(jInt(tracksRep, std::string("current_index")), 1);
        NT_COMPARE(jStr(tracksRep, std::string("name")), jStr(autoSnap, std::string("name")));
        const Json snapTracks = jArr(tracksRep, std::string("tracks"));
        NT_COMPARE(snapTracks.size(), 2);
        NT_COMPARE(jStr(asObj(snapTracks.at(0)), std::string("path")), fx.track2Path);
        NT_COMPARE(jStr(asObj(snapTracks.at(1)), std::string("path")), fx.track4Path);

        const Json pagedRep = client.request(std::string("queue-snapshot-tracks"), {
            {std::string("key"), snapKey},
            {std::string("offset"), 1},
            {std::string("limit"), 1},
        });
        NT_VERIFY(jBool(pagedRep, std::string("ok")));
        NT_COMPARE(jInt(pagedRep, std::string("total_count")), 2);
        NT_COMPARE(jBool(pagedRep, std::string("has_more")), false);
        NT_COMPARE(jArr(pagedRep, std::string("tracks")).size(), 1);
        NT_COMPARE(jStr(asObj(jArr(pagedRep, std::string("tracks")).at(0)), std::string("path")),
                 fx.track4Path);
    }

    // Extension catalogue open on unavailable extension must fail immediately (no dead route_id),
    // and browsing a missing/closed route must signal route_closed: true.
    {
        const Json badOpen = client.request(std::string("extension-catalogue-open"), {
            {std::string("extension_id"), std::string("org.example.missing")},
            {std::string("destination"), std::string("home")},
        });
        NT_COMPARE(jBool(badOpen, std::string("ok")), false);
        NT_COMPARE(jStr(badOpen, std::string("code")), std::string("capability_denied"));
        NT_VERIFY(!badOpen.contains(std::string("route_id")));

        const Json badBrowse = client.request(std::string("extension-catalogue-browse"), {
            {std::string("route_id"), nt::randomUuid()},
        });
        NT_COMPARE(jBool(badBrowse, std::string("ok")), false);
        NT_COMPARE(jBool(badBrowse, std::string("route_closed")), true);
    }

    const Json shutdownRep = client.request(std::string("runtime-shutdown"), {
        {std::string("wait"), true},
    });
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    client.close();
}

void RuntimeIpcV2Test::multiplexedUncappedTrackAdvanceAndArtworkStatus()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    // Shorten track1 and track3 to 450 ms so natural advance and repeat-all wrap-around
    // complete rapidly and deterministically on fakesink.
    NT_VERIFY(writeSilentWav(fx.track1Path, 450));
    NT_VERIFY(writeSilentWav(fx.track3Path, 450));
    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));

    // 1. Handshake advertises multiplexed_requests and echoes request_id.
    const Json hello = client.requestWithId(std::string("hello"), std::int64_t{1}, {
        {std::string("client_id"), std::string("v2-mux-client")},
    });
    NT_VERIFY(jBool(hello, std::string("ok")));
    NT_COMPARE(jInt64(hello, std::string("request_id")), std::int64_t{1});
    NT_COMPARE(jBool(hello, std::string("multiplexed_requests")), true);

    const Json subRep = subscriber.requestWithId(std::string("subscribe"), std::string("sub-1"), {
        {std::string("domains"), Json::array({
            std::string("playback"), std::string("queue"), std::string("artwork"), std::string("library"),
        })},
    });
    NT_VERIFY(jBool(subRep, std::string("ok")));
    NT_COMPARE(jStr(subRep, std::string("request_id")), std::string("sub-1"));

    // 2. Multiplexed requests: fire deferred library-tracks + artwork-resolve ahead of
    //    synchronous status + play-pause; verify every reply echoes its request_id and
    //    synchronous commands are never head-of-line blocked.
    {
        client.sendAsyncWithId(std::string("library-tracks"), std::int64_t{10}, {
            {std::string("offset"), 0},
            {std::string("limit"), 0},
        });
        client.sendAsyncWithId(std::string("artwork-resolve"), std::int64_t{11}, {
            {std::string("source"), std::string("local")},
            {std::string("directory"), fx.album1Dir},
            {std::string("size"), 256},
        });
        client.sendAsyncWithId(std::string("status"), std::int64_t{12});
        client.sendAsyncWithId(std::string("play-pause"), std::string("pp-13"));
        client.flush();

        const std::vector<Json> replies = client.readReplies(4, 10000);
        NT_COMPARE(replies.size(), 4);
        std::unordered_map<std::string, Json> byId;
        int statusPos = -1;
        int tracksPos = -1;
        for (int i = 0; i < replies.size(); ++i) {
            const Json &r = replies.at(i);
            NT_VERIFY2(jBool(r, std::string("ok")),
                     std::string(jDump(r)).c_str());
            const Json idVal = jVal(r, std::string("request_id"));
            const std::string key = idVal.is_string() ? asStr(idVal) : std::to_string(asInt64(idVal));
            byId[key] = r;
            if (key == std::string("12")) statusPos = i;
            if (key == std::string("10")) tracksPos = i;
        }
        NT_VERIFY(byId.contains(std::string("10")));
        NT_VERIFY(byId.contains(std::string("11")));
        NT_VERIFY(byId.contains(std::string("12")));
        NT_VERIFY(byId.contains(std::string("pp-13")));
        NT_VERIFY2(statusPos >= 0 && tracksPos >= 0 && statusPos < tracksPos,
                 "Expected synchronous status (id=12) to reply ahead of deferred library-tracks (id=10)");
        // Uncapped library-tracks (limit: 0) returned all 3 seeded tracks.
        NT_COMPARE(jInt(mapVal(byId, std::string("10")), std::string("total_count")), 3);
        NT_COMPARE(jArr(mapVal(byId, std::string("10")), std::string("tracks")).size(), 3);
        NT_COMPARE(jBool(mapVal(byId, std::string("10")), std::string("has_more")), false);
        // Artwork resolve returned ready status + cache_key.
        NT_COMPARE(jStr(mapVal(byId, std::string("11")), std::string("status")), std::string("ready"));
        NT_VERIFY(!jStr(mapVal(byId, std::string("11")), std::string("cache_key")).empty());
    }

    // 3. Uncapped limit: 0 on library-artists, library-albums, library-tracks, files-list, history-list, search-query.
    {
        const Json allArtists = client.requestWithId(std::string("library-artists"), std::int64_t{20}, {
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allArtists, std::string("ok")));
        NT_COMPARE(jInt(allArtists, std::string("total_count")), 2);
        NT_COMPARE(jArr(allArtists, std::string("artists")).size(), 2);
        NT_COMPARE(jBool(allArtists, std::string("has_more")), false);

        const Json allAlbums = client.requestWithId(std::string("library-albums"), std::int64_t{21}, {
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allAlbums, std::string("ok")));
        NT_COMPARE(jInt(allAlbums, std::string("total_count")), 2);
        NT_COMPARE(jArr(allAlbums, std::string("albums")).size(), 2);
        NT_COMPARE(jBool(allAlbums, std::string("has_more")), false);

        const Json allFiles = client.requestWithId(std::string("files-list"), std::int64_t{22}, {
            {std::string("mode"), std::string("system")},
            {std::string("directory"), fx.album1Dir},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allFiles, std::string("ok")));
        NT_COMPARE(jArr(allFiles, std::string("tracks")).size(), 2);
        NT_COMPARE(jBool(allFiles, std::string("has_more")), false);

        const Json allHistory = client.requestWithId(std::string("history-list"), std::int64_t{23}, {
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allHistory, std::string("ok")));
        NT_COMPARE(jArr(allHistory, std::string("rows")).size(),
                 jInt(allHistory, std::string("total_listens")));
        NT_COMPARE(jBool(allHistory, std::string("has_more")), false);

        const Json allSearch = client.requestWithId(std::string("search-query"), std::int64_t{24}, {
            {std::string("query"), std::string("artist")},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allSearch, std::string("ok")));
        NT_COMPARE(jArr(allSearch, std::string("results")).size(), 3);
        NT_COMPARE(jBool(allSearch, std::string("has_more")), false);

        const Json plCreate = client.requestWithId(std::string("playlist-create"), std::int64_t{25}, {
            {std::string("name"), std::string("Uncapped List")},
            {std::string("paths"), Json::array({fx.track1Path, fx.track2Path, fx.track3Path})},
        });
        NT_VERIFY(jBool(plCreate, std::string("ok")));
        const std::int64_t plId = jInt64(plCreate, std::string("id"));
        const Json allPlTracks = client.requestWithId(std::string("playlist-tracks"), std::int64_t{26}, {
            {std::string("id"), plId},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allPlTracks, std::string("ok")));
        NT_COMPARE(jInt(allPlTracks, std::string("total_count")), 3);
        NT_COMPARE(jArr(allPlTracks, std::string("items")).size(), 3);
        NT_COMPARE(jBool(allPlTracks, std::string("has_more")), false);

        NT_VERIFY(jBool(client.requestWithId(std::string("queue-replace"), std::int64_t{27}, {
            {std::string("paths"), Json::array({fx.track1Path, fx.track2Path, fx.track3Path})},
            {std::string("index"), 0},
        }), std::string("ok")));
        NT_VERIFY(jBool(client.requestWithId(std::string("queue-snapshot-save-as"), std::int64_t{28}, {
            {std::string("name"), std::string("Uncapped Snap")},
        }), std::string("ok")));
        const Json snapList = client.requestWithId(std::string("queue-snapshots-list"), std::int64_t{29});
        NT_VERIFY(jBool(snapList, std::string("ok")));
        const std::string snapKey = jStr(asObj(jArr(snapList, std::string("saved")).at(0)), std::string("key"));
        NT_VERIFY(!snapKey.empty());
        const Json allSnapTracks = client.requestWithId(std::string("queue-snapshot-tracks"), std::string("snap-0"), {
            {std::string("key"), snapKey},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allSnapTracks, std::string("ok")));
        NT_COMPARE(jInt(allSnapTracks, std::string("total_count")), 3);
        NT_COMPARE(jArr(allSnapTracks, std::string("tracks")).size(), 3);
        NT_COMPARE(jBool(allSnapTracks, std::string("has_more")), false);
    }

    // 4. Pin #8: artwork-resolve status (ready, definitive_missing, transient_missing),
    //    force_check: true, artwork domain events, and artwork-cache-clear.
    {
        subscriber.clearEvents();

        // Existing directory without cover -> definitive_missing (and cached negatively).
        const Json defMiss = client.requestWithId(std::string("artwork-resolve"), std::int64_t{30}, {
            {std::string("source"), std::string("local")},
            {std::string("directory"), fx.album2Dir},
            {std::string("size"), 200},
        });
        NT_VERIFY(jBool(defMiss, std::string("ok")));
        NT_COMPARE(jBool(defMiss, std::string("hit")), false);
        NT_COMPARE(jStr(defMiss, std::string("status")), std::string("definitive_missing"));

        // Nonexistent directory -> transient_missing.
        const Json transLocal = client.requestWithId(std::string("artwork-resolve"), std::int64_t{31}, {
            {std::string("source"), std::string("local")},
            {std::string("directory"), fx.tempDir.filePathString(std::string("does-not-exist-yet"))},
            {std::string("size"), 200},
        });
        NT_VERIFY(jBool(transLocal, std::string("ok")));
        NT_COMPARE(jBool(transLocal, std::string("hit")), false);
        NT_COMPARE(jStr(transLocal, std::string("status")), std::string("transient_missing"));

        // Unavailable extension -> transient_missing; missing ref -> definitive_missing.
        const Json transExt = client.requestWithId(std::string("artwork-resolve"), std::int64_t{32}, {
            {std::string("source"), std::string("extension")},
            {std::string("extension_id"), std::string("org.example.unavailable")},
            {std::string("artwork_ref"), std::string("thumb-1")},
            {std::string("size"), 256},
        });
        NT_VERIFY(jBool(transExt, std::string("ok")));
        NT_COMPARE(jBool(transExt, std::string("hit")), false);
        NT_COMPARE(jStr(transExt, std::string("status")), std::string("transient_missing"));

        const Json defExt = client.requestWithId(std::string("artwork-resolve"), std::int64_t{33}, {
            {std::string("source"), std::string("extension")},
            {std::string("extension_id"), std::string("org.example.unavailable")},
            {std::string("artwork_ref"), std::string{}},
        });
        NT_VERIFY(jBool(defExt, std::string("ok")));
        NT_COMPARE(jBool(defExt, std::string("hit")), false);
        NT_COMPARE(jStr(defExt, std::string("status")), std::string("definitive_missing"));

        // A negative is reusable while the directory is unchanged.
        const Json cachedMiss = client.requestWithId(std::string("artwork-resolve"), std::int64_t{34}, {
            {std::string("source"), std::string("local")},
            {std::string("directory"), fx.album2Dir},
            {std::string("size"), 200},
            {std::string("force_check"), false},
        });
        NT_VERIFY(jBool(cachedMiss, std::string("ok")));
        NT_COMPARE(jBool(cachedMiss, std::string("hit")), false);
        NT_COMPARE(jStr(cachedMiss, std::string("status")), std::string("definitive_missing"));

        // Creating the sidecar must invalidate that negative without a forced
        // check, an unrelated library notification or an explicit cache clear.
        NT_VERIFY(writeSolidPng(joinPath(fx.album2Dir, std::string("cover.png")), 160, 160, 200, 60, 40));
        const auto discovered = client.request(std::string("artwork-resolve"), {
            {std::string("source"), std::string("local")},
            {std::string("directory"), fx.album2Dir},
            {std::string("size"), 200},
        });
        NT_VERIFY(jBool(discovered, std::string("ok")));
        NT_VERIFY(jBool(discovered, std::string("hit")));
        NT_COMPARE(jStr(discovered, std::string("status")), std::string("ready"));

        const std::string extraRoot = joinPath(fx.tempDir.path(), std::string("extra-root"));
        NT_VERIFY(mkpath(extraRoot));
        NT_VERIFY(jBool(client.request(std::string("library-roots-add"), {{std::string("path"), extraRoot}}), std::string("ok")));
        NT_VERIFY(subscriber.waitForEvent([](const auto &ev) {
            return jStr(ev, std::string("domain")) == std::string("library")
                && ev.contains(std::string("library_revision"));
        }));
        NT_VERIFY(jBool(subscriber.request(std::string("status")), std::string("ok")));
        NT_VERIFY(std::ranges::none_of(subscriber.events(), [](const auto &ev) {
            return jStr(ev, std::string("domain")) == std::string("artwork")
                && jBool(ev, std::string("invalidated"));
        }));

        const Json forcedHit = client.requestWithId(std::string("artwork-resolve"), std::int64_t{35}, {
            {std::string("source"), std::string("local")},
            {std::string("directory"), fx.album2Dir},
            {std::string("size"), 200},
            {std::string("force_check"), false},
        });
        NT_VERIFY(jBool(forcedHit, std::string("ok")));
        NT_COMPARE(jBool(forcedHit, std::string("hit")), true);
        NT_COMPARE(jStr(forcedHit, std::string("status")), std::string("ready"));
        const std::string forcedKey = jStr(forcedHit, std::string("cache_key"));
        const std::string forcedPath = jStr(forcedHit, std::string("path"));
        NT_COMPARE(forcedKey, jStr(discovered, std::string("cache_key")));
        NT_VERIFY(!forcedKey.empty());
        NT_VERIFY(nt::fileExists(forcedPath));
        const auto originalStat = fileMtimeSecs(forcedPath);
        const Json unchanged = client.requestWithId(std::string("artwork-resolve"), std::int64_t{37}, {
            {std::string("source"), std::string("local")},
            {std::string("directory"), fx.album2Dir},
            {std::string("size"), 200},
            {std::string("force_check"), true},
        });
        NT_COMPARE(jStr(unchanged, std::string("path")), forcedPath);
        NT_COMPARE(fileMtimeSecs(forcedPath), originalStat);

        NT_VERIFY2(subscriber.waitForEvent([&](const Json &ev) {
            return jStr(ev, std::string("domain")) == std::string("artwork")
                && jStr(ev, std::string("cache_key")) == forcedKey
                && jBool(ev, std::string("invalidated"), true) == false;
        }, 5000), "Expected artwork_updated domain event on newly materialized cover");

        subscriber.clearEvents();
        const Json cleared = client.requestWithId(std::string("artwork-cache-clear"), std::int64_t{36});
        NT_VERIFY(jBool(cleared, std::string("ok")));
        NT_COMPARE(jBool(cleared, std::string("cleared")), true);
        NT_VERIFY(!nt::fileExists(forcedPath));
        NT_VERIFY2(subscriber.waitForEvent([](const Json &ev) {
            return jStr(ev, std::string("domain")) == std::string("artwork")
                && jBool(ev, std::string("invalidated")) == true;
        }, 5000), "Expected artwork invalidation domain event on artwork-cache-clear");
    }

    // 5. Pin #6: Natural track advance & repeat-all wrap-around emit playback covering
    //    deltas carrying the NEW track's title, path, duration, and artwork_key immediately.
    {
        NT_VERIFY(jBool(client.requestWithId(std::string("repeat"), std::int64_t{40}, {
            {std::string("mode"), std::string("all")},
        }), std::string("ok")));

        subscriber.clearEvents();
        const Json repQueue = client.requestWithId(std::string("queue-replace"), std::int64_t{41}, {
            {std::string("paths"), Json::array({fx.track1Path, fx.track3Path})},
            {std::string("index"), 0},
        });
        NT_VERIFY2(jBool(repQueue, std::string("ok")),
                 std::string(jDump(repQueue)).c_str());
        const Json repPlay = client.requestWithId(std::string("queue-jump"), std::int64_t{42}, {
            {std::string("index"), 0},
        });
        NT_VERIFY2(jBool(repPlay, std::string("ok")),
                 std::string(jDump(repPlay)).c_str());
        const std::string artKey1 = jStr(jObj(repPlay, std::string("status")), std::string("artwork_key"));
        NT_VERIFY(!artKey1.empty());

        // Wait for natural track advance from track1 ("Café Sunrise") -> track3 ("Neon Drift").
        std::string artKey3;
        NT_VERIFY2(subscriber.waitForEvent([&](const Json &ev) {
            if (jVal(ev, std::string("domain")) != std::string("playback")) return false;
            const Json keys = jArr(ev, std::string("changed_keys"));
            if (!jArrContains(keys, std::string("current_track"))) return false;
            const Json st = jObj(ev, std::string("status"));
            const Json tr = jObj(st, std::string("track"));
            const Json fi = jObj(st, std::string("file"));
            const std::string ak = jStr(st, std::string("artwork_key"));
            const std::int64_t durMs = jInt64(jObj(st, std::string("timebase")), std::string("duration_ms"), 0);
            if (jStr(tr, std::string("title")) == std::string("Neon Drift")
                && jStr(fi, std::string("path")) == fx.track3Path
                && durMs > 0
                && !ak.empty() && ak != artKey1) {
                artKey3 = ak;
                return true;
            }
            return false;
        }, 8000), "Expected playback covering delta for natural advance to Track 2 (Neon Drift)");

        // Wait for repeat-all wrap-around back from track3 ("Neon Drift") -> track1 ("Café Sunrise").
        subscriber.clearEvents();
        NT_VERIFY2(subscriber.waitForEvent([&](const Json &ev) {
            if (jVal(ev, std::string("domain")) != std::string("playback")) return false;
            const Json keys = jArr(ev, std::string("changed_keys"));
            if (!jArrContains(keys, std::string("current_track"))) return false;
            const Json st = jObj(ev, std::string("status"));
            const Json tr = jObj(st, std::string("track"));
            const Json fi = jObj(st, std::string("file"));
            const std::string ak = jStr(st, std::string("artwork_key"));
            const std::int64_t durMs = jInt64(jObj(st, std::string("timebase")), std::string("duration_ms"), 0);
            return jStr(tr, std::string("title")) == std::string("Café Sunrise")
                && jStr(fi, std::string("path")) == fx.track1Path
                && durMs > 0
                && ak == artKey1 && ak != artKey3;
        }, 8000), "Expected playback covering delta for repeat-all wrap-around back to Track 1 (Café Sunrise)");
    }

    const Json shutdownRep = client.requestWithId(std::string("runtime-shutdown"), std::int64_t{99}, {
        {std::string("wait"), true},
    });
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    client.close();
    subscriber.close();
}

void RuntimeIpcV2Test::playlistActivationSkipsUnplayableRows()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    std::int64_t playlistId = 0;
    {
        PlaylistDatabase playlists("ipc-activation-fixture");
        NT_VERIFY(playlists.open(joinPath(fx.dataDir, std::string("playlists.sqlite"))));
        playlistId = playlists.createPlaylist("Activation order");
        NT_VERIFY(playlistId > 0);
        PlaylistItem pending;
        pending.status = PlaylistItemStatus::Pending;
        pending.titleSnapshot = "Unresolved recording";
        PlaylistItem first;
        first.trackPath = fx.track1Path;
        PlaylistItem second;
        second.trackPath = fx.track2Path;
        NT_COMPARE(playlists.appendItems(playlistId, {pending, first, second}).size(), std::size_t(3));
    }

    NT_VERIFY(fx.start());
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {{std::string("client_id"), std::string("playlist-activation")},
                                        {std::string("access_tier"), std::string("interactive")}}), std::string("ok")));
    const auto items = jArr(client.request(std::string("playlist-tracks"), {{std::string("id"), playlistId}}), std::string("items"));
    NT_COMPARE(items.size(), 3);
    NT_COMPARE(jStr(asObj(items.at(0)), std::string("status")), std::string("pending"));

    const auto activate = [&](int ordinal) {
        return client.request(std::string("playlist-play"), {{std::string("id"), playlistId}, {std::string("index"), ordinal}});
    };
    const auto first = activate(1);
    NT_VERIFY2(jBool(first, std::string("ok")), std::string(jDump(first, 2)).c_str());
    const auto queue = jObj(jObj(first, std::string("status")), std::string("queue"));
    NT_COMPARE(jInt(queue, std::string("count")), 2);
    NT_COMPARE(jInt(queue, std::string("current_index"), -1), 0);
    const auto tracks = jArr(client.request(std::string("queue")), std::string("tracks"));
    NT_COMPARE(jStr(asObj(tracks.at(0)), std::string("path")), fx.track1Path);
    NT_COMPARE(jStr(asObj(tracks.at(1)), std::string("path")), fx.track2Path);
    const auto refused = activate(0);
    NT_VERIFY(!jBool(refused, std::string("ok")));
    NT_COMPARE(jStr(refused, std::string("code")), std::string("unplayable-playlist-item"));
    const auto after = jObj(client.request(std::string("status")), std::string("queue"));
    NT_COMPARE(jInt64(after, std::string("revision")), jInt64(queue, std::string("revision")));
    NT_COMPARE(jInt(after, std::string("current_index"), -1), 0);
    const auto second = activate(2);
    NT_VERIFY(jBool(second, std::string("ok")));
    NT_COMPARE(jInt(jObj(jObj(second, std::string("status")), std::string("queue")), std::string("current_index"), -1), 1);
}

void RuntimeIpcV2Test::completeCorePlaylistInputs()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore());
    NT_VERIFY(fx.start());
    JsonIpcClient client, other;
    const auto ok = [](const Json &r) { return jBool(r, std::string("ok")); };
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(other.connectTo(fx.socketPath));
    NT_VERIFY(ok(client.request(std::string("hello"), {{std::string("client_id"), std::string("owner")}})));
    NT_VERIFY(ok(other.request(std::string("hello"), {{std::string("client_id"), std::string("observer")}})));
    NT_VERIFY(ok(client.request(std::string("library-scan-start"))));
    NT_VERIFY(nt::waitFor([&] {
        const auto status = client.request(std::string("library-scan-status"));
        return ok(status) && !jBool(status, std::string("running")) && jVal(status, std::string("last_outcome")).is_object();
    }, 15000));

    const auto create = [&](const Json &paths) {
        return client.request(std::string("playlist-create"), {{std::string("name"), std::string("Paths")}, {std::string("paths"), paths}});
    };
    const auto empty = create(Json::array());
    NT_VERIFY(ok(empty));
    NT_COMPARE(jInt(empty, std::string("added"), -1), 0);
    const Json repeat = Json::array({fx.track2Path, fx.track1Path, fx.track2Path});
    const auto created = create(repeat);
    NT_VERIFY2(ok(created), std::string(jDump(created, 2)).c_str());
    NT_COMPARE(jInt(created, std::string("added")), 3);
    const Json target{{std::string("core_id"), jVal(created, std::string("core_id"))}};
    const auto rows = [&] { return jArr(client.request(std::string("playlist-tracks"), target), std::string("items")); };
    const auto add = [&](const Json &paths) {
        auto args = target;
        args[std::string("paths")] = paths;
        return client.request(std::string("playlist-add-items"), args);
    };
    const auto before = rows();
    NT_COMPARE(before.size(), 3);
    NT_COMPARE(jInt(add(repeat), std::string("added")), 3);
    const auto after = rows();
    NT_COMPARE(after.size(), 6);
    std::unordered_set<std::string> ids;
    for (std::size_t i = 0; i < after.size(); ++i) {
        const auto item = asObj(after[i]);
        NT_COMPARE(jDump(jVal(jObj(item, std::string("track")), std::string("path"))), jDump(Json(repeat.at(i % 3))));
        NT_VERIFY(!jStr(item, std::string("recording_id")).empty());
        ids.insert(jStr(item, std::string("occurrence_id")));
    }
    NT_COMPARE(ids.size(), 6);
    NT_VERIFY(!ids.contains(std::string{}));
    const auto missing = fx.mediaDir + std::string("/missing.wav");
    for (const auto &bad : std::vector<Json>{42, Json(nullptr), Json::array({missing}),
             Json::array({fx.track1Path, missing}), Json::array({fx.track1Path, false}),
             Json::array({fx.track1Path, std::string{}}), Json::array({fx.track1Path, std::string("relative")})}) {
        NT_VERIFY(!ok(create(bad)));
        NT_VERIFY(!ok(add(bad)));
    }
    NT_VERIFY(!ok(add(Json::array())));
    NT_COMPARE(jArr(client.request(std::string("playlists-list")), std::string("playlists")).size(), 2);
    NT_VERIFY(!ok(other.request(std::string("playlist-undo"), target)));
    NT_COMPARE(rows(), after);
    NT_VERIFY(ok(client.request(std::string("playlist-undo"), target)));
    NT_COMPARE(rows(), before);
    NT_VERIFY(!ok(client.request(std::string("playlist-undo"), target)));
    NT_VERIFY(ok(client.request(std::string("playlist-redo"), target)));
    NT_COMPARE(rows(), after);
}

void RuntimeIpcV2Test::playlistOrderedEdits_data()
{
    nt::addRow("legacy", false);
    nt::addRow("core", true);
}

void RuntimeIpcV2Test::playlistOrderedEdits()
{
    const auto core = nt::fetch<bool>();
    RuntimeFixture fx;
    NT_VERIFY(core ? fx.seedCore() : fx.seed());
    NT_VERIFY(fx.start());
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    const auto ok = [](const Json &r) { return jBool(r, std::string("ok")); };
    const auto hello = client.request(std::string("hello"), {{std::string("client_id"), std::string("ordered-test")}, {std::string("access_tier"), std::string("admin")}});
    NT_VERIFY(ok(hello));
    if (core) {
        NT_VERIFY(ok(client.request(std::string("library-scan-start"))));
        NT_VERIFY(nt::waitFor([&] {
            const auto status = client.request(std::string("library-scan-status"));
            return ok(status) && !jBool(status, std::string("running")) && jVal(status, std::string("last_outcome")).is_object();
        }, 15000));
    }
    const auto create = client.request(std::string("playlist-create"), {
        {std::string("name"), std::string("Twins")}, {std::string("paths"), Json::array({fx.track1Path, fx.track2Path, fx.track1Path})}});
    NT_VERIFY(ok(create));
    const auto key = core ? std::string("core_id") : std::string("id");
    const auto item = core ? std::string("occurrence_id") : std::string("item_id");
    const auto order = core ? std::string("occurrence_ids") : std::string("item_ids");
    const auto anchor = core ? std::string("after_occurrence_id") : std::string("after_item_id");
    const Json target{{key, jVal(create, key)}};
    const auto read = [&] { return client.request(std::string("playlist-tracks"), target); };
    const auto ids = [&](const Json &r) {
        Json rows = Json::array();
        for (const auto &row : jArr(r, std::string("items"))) rows.push_back(jVal(asObj(row), item));
        return rows;
    };
    const auto edit = [&](const Json &page, const std::string &cmd, Json args) {
        args[key] = jVal(create, key);
        args[std::string("expected_playlist_revision")] = jVal(page, std::string("revision"));
        args[std::string("playlist_basis")] = jVal(page, std::string("playlist_basis"));
        args[std::string("store_generation")] = jStr(hello, std::string("generation"));
        return client.request(cmd, args);
    };
    const auto page = read();
    const auto abc = ids(page);
    NT_COMPARE(abc.size(), 3);
    NT_VERIFY(abc.front() != abc.back());
    const Json cab = Json::array({abc.at(2), abc.at(0), abc.at(1)});
    NT_VERIFY(ok(edit(page, std::string("playlist-move-items"), {{order, cab}})));
    NT_COMPARE(ids(read()), cab);
    NT_VERIFY(!ok(edit(page, std::string("playlist-reorder-items"), {{order, abc}})));
    const Json paste{{anchor, abc.at(0)}, {std::string("paths"), Json::array({fx.track2Path, fx.track2Path})}};
    NT_VERIFY(!ok(edit(page, std::string("playlist-insert-items"), paste)));
    NT_COMPARE(ids(read()), cab);
    NT_VERIFY(ok(client.request(std::string("playlist-undo"), target)));
    NT_COMPARE(ids(read()), abc);
    NT_VERIFY(!ok(edit(page, std::string("playlist-insert-items"), paste)));
    auto missing = paste;
    missing[anchor] = Json(nullptr);
    NT_VERIFY(!ok(edit(read(), std::string("playlist-insert-items"), missing)));
    missing = paste;
    missing[std::string("paths")] = Json::array({fx.track1Path, fx.track2Path + std::string(".missing")});
    NT_VERIFY(!ok(edit(read(), std::string("playlist-insert-items"), missing)));
    NT_COMPARE(ids(read()), abc);
    const auto inserted = edit(read(), std::string("playlist-insert-items"), paste);
    NT_VERIFY2(ok(inserted), std::string(jDump(inserted, 2)).c_str());
    const auto fresh = jArr(inserted, order);
    NT_COMPARE(fresh.size(), 2);
    NT_VERIFY(fresh.front() != fresh.back());
    const Json finalOrder = Json::array({abc.at(0), fresh.front(), fresh.back(), abc.at(1), abc.at(2)});
    NT_COMPARE(ids(read()), finalOrder);
    NT_VERIFY(ok(client.request(std::string("playlist-undo"), target)));
    NT_COMPARE(ids(read()), abc);
    NT_VERIFY(ok(client.request(std::string("playlist-redo"), target)));
    NT_COMPARE(ids(read()), finalOrder);
}

void RuntimeIpcV2Test::playlistEditions_data()
{
    nt::addRow("legacy", false, false);
    nt::addRow("heap", true, false);
    nt::addRow("mapped", true, true);
}

void RuntimeIpcV2Test::playlistEditions()
{
    const auto [core, mapped] = nt::fetch<bool, bool>();
    RuntimeFixture fx;
    NT_VERIFY(core ? fx.seedCore() : fx.seed(true));
    if (core) {
        NT_VERIFY(writeTaggedWav(fx.track3Path, "Cobalt", "Artist Alpha", "Artist Alpha", "Album One",
                               "2022", "1/2", 2000, 0x33));
        NT_VERIFY(writeTaggedWav(fx.track4Path, "Dusk", "Artist Alpha", "Artist Alpha", "Album One",
                               "2022", "2/2", 2200, 0x44));
    }
    NT_VERIFY(fx.start());
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    const auto ok = [](const Json &r) { return jBool(r, std::string("ok")); };
    const auto hello = client.request(std::string("hello"), {{std::string("client_id"), std::string("edition-test")}, {std::string("access_tier"), std::string("admin")}});
    NT_VERIFY(ok(hello));
    if (core) {
        NT_VERIFY(ok(client.request(std::string("library-scan-start"))));
        NT_VERIFY(nt::waitFor([&] {
            const auto status = client.request(std::string("library-scan-status"));
            return ok(status) && jBool(status, std::string("idle")) && !jBool(status, std::string("running")) && jVal(status, std::string("last_outcome")).is_object();
        }, 15000));
        if (mapped) {
            NT_VERIFY(ok(client.request(std::string("search-query"), {{std::string("query"), std::string("aurora")}}, 15000)));
            NT_VERIFY(nt::fileExists(fx.stateRoot + std::string("/cache/projections/catalogue-") + fx.coreGeneration + std::string(".idx")));
        }
    }
    const auto page = client.request(std::string("library-albums"), {{std::string("sort"), std::string("year")}, {std::string("limit"), 1}});
    NT_VERIFY(jBool(page, std::string("playlist_editions")));
    NT_COMPARE(jInt(page, std::string("total_count")), 2);
    const auto second = client.request(std::string("library-albums"), {{std::string("sort"), std::string("year")}, {std::string("offset"), 1}});
    const auto a = asObj(jArr(page, std::string("albums")).at(0));
    const auto b = asObj(jArr(second, std::string("albums")).at(0));
    NT_COMPARE(jDump(jVal(a, std::string("title"))), jDump(Json(jVal(b, std::string("title")))));
    const auto key = std::string("selection_key");
    const auto artist = std::string("album_artist");
    NT_COMPARE(jVal(a, key) != jVal(b, key), core);
    const auto filtered = client.request(std::string("library-tracks"), {{std::string("filter"), std::string("Sunrise")}, {std::string("limit"), 1}});
    NT_VERIFY(ok(filtered));
    const auto queue = [&] { return jVal(jObj(client.request(std::string("status")), std::string("queue")), std::string("revision")); };
    const auto originalQueue = queue();
    Json args{{std::string("albums"), Json::array({jVal(b, key)})}, {std::string("album_artists"), Json::array({jVal(b, artist)})},
                     {std::string("library_revision"), jVal(page, std::string("revision"))},
                     {std::string("store_generation"), jStr(hello, std::string("generation"))}, {std::string("name"), std::string("Editions")}};
    const auto created = client.request(std::string("playlist-create"), args);
    NT_VERIFY2(ok(created), std::string(jDump(created, 2)).c_str());
    const auto lists = [&] { return client.request(std::string("playlists-list")); };
    const auto list = lists();
    NT_COMPARE(jArr(list, std::string("playlists")).size(), 1);
    const auto pl = asObj(jArr(list, std::string("playlists")).front());
    Json target{{std::string("id"), jVal(pl, std::string("id"))}, {std::string("core_id"), jVal(pl, std::string("core_id"))}};
    const auto read = [&] { return jArr(client.request(std::string("playlist-tracks"), target), std::string("items")); };
    const auto paths = [](const Json &items) {
        std::vector<std::string> out;
        for (const auto &item : items) out.push_back(jStr(jObj(asObj(item), "track"), "path"));
        return out;
    };
    std::vector<std::string> edition{fx.track3Path};
    if (core) edition.push_back(fx.track4Path);
    const auto first = read();
    NT_COMPARE(paths(first), edition);
    args[std::string("albums")] = Json::array({jVal(b, key), jVal(a, key)});
    args[std::string("album_artists")] = Json::array({jVal(b, artist), jVal(a, artist)});
    const auto add = [&](Json request) {
        request[std::string("id")] = jVal(target, std::string("id"));
        request[std::string("core_id")] = jVal(target, std::string("core_id"));
        return client.request(std::string("playlist-add-items"), request);
    };
    args[std::string("playlists_revision")] = jVal(list, std::string("revision"));
    for (const auto &invalid : std::vector<std::pair<std::string, Json>>{
             {std::string("albums"), Json::array({jVal(b, key), std::string("missing")})},
             {std::string("albums"), Json::array({jVal(b, key), std::string{}})},
             {std::string("albums"), Json::array({jVal(b, key), false})},
             {std::string("albums"), Json::array()}, {std::string("album_artists"), Json::array()},
             {std::string("library_revision"), 0}, {std::string("store_generation"), std::string("stale")},
             {std::string("paths"), Json::array({fx.track1Path})}}) {
        auto bad = args;
        bad[invalid.first] = invalid.second;
        NT_VERIFY(!ok(add(bad)));
        NT_VERIFY(!ok(client.request(std::string("playlist-create"), bad)));
    }
    auto incomplete = args;
    incomplete.erase(std::string("albums"));
    NT_VERIFY(!ok(client.request(std::string("playlist-create"), incomplete)));
    auto wrongTarget = args;
    wrongTarget[std::string("id")] = jInt64(pl, std::string("id")) + 1;
    wrongTarget[std::string("core_id")] = jVal(pl, std::string("core_id"));
    NT_VERIFY(!ok(client.request(std::string("playlist-add-items"), wrongTarget)));
    const auto refreshed = lists();
    NT_COMPARE(jArr(refreshed, std::string("playlists")), jArr(list, std::string("playlists")));
    NT_COMPARE(read(), first);
    // Make a fresh selection after the refusal cases, including any completed scan notifications.
    const auto current = client.request(std::string("library-albums"), {{std::string("sort"), std::string("year")}});
    const auto currentAlbums = jArr(current, std::string("albums"));
    NT_COMPARE(currentAlbums.size(), 2);
    NT_COMPARE(jDump(jVal(asObj(currentAlbums.front()), key)), jDump(Json(jVal(a, key))));
    NT_COMPARE(jDump(jVal(asObj(currentAlbums.back()), key)), jDump(Json(jVal(b, key))));
    args[std::string("library_revision")] = jVal(current, std::string("revision"));
    args[std::string("playlists_revision")] = jVal(refreshed, std::string("revision"));
    const auto appended = add(args);
    NT_VERIFY2(ok(appended), std::string(jDump(appended, 2)).c_str());
    const auto full = read();
    {
        std::vector<std::string> expectedPaths = edition;
        expectedPaths.insert(expectedPaths.end(), edition.begin(), edition.end());
        expectedPaths.push_back(fx.track1Path);
        expectedPaths.push_back(fx.track2Path);
        NT_COMPARE(paths(full), expectedPaths);
    }
    std::unordered_set<std::string> ids;
    for (const auto &item : full) ids.insert(jDump(jVal(asObj(item), core ? "occurrence_id" : "item_id")));
    NT_COMPARE(ids.size(), full.size());
    NT_VERIFY(!ok(add(args)));
    NT_COMPARE(read(), full);
    NT_VERIFY(ok(client.request(std::string("playlist-undo"), target)));
    NT_COMPARE(read(), first);
    NT_VERIFY(ok(client.request(std::string("playlist-redo"), target)));
    NT_COMPARE(paths(read()), paths(full));
    NT_COMPARE(queue(), originalQueue);
}

void RuntimeIpcV2Test::importedPlaylistLifecycle_data()
{
    nt::addRow("legacy", false);
    nt::addRow("core", true);
}

void RuntimeIpcV2Test::importedPlaylistLifecycle()
{
    const auto core = nt::fetch<bool>();
    RuntimeFixture fx;
    NT_VERIFY(core ? fx.seedCore() : fx.seed());
    const std::string duplicate = joinPath(fx.album1Dir, std::string("03-second-take.wav"));
    const std::string title = core ? std::string("Aurora") : std::string("Café Sunrise");
    const std::string approximate = core ? std::string("Artist Beta Cobalt") : std::string("Artist Beta Neon Drift");
    std::int64_t missingId = 0;
    std::string blockedPlaylist, blockedRecording;
    if (core) {
        NT_VERIFY(writeTaggedWav(duplicate, "Aurora", "Artist Alpha", "Artist Alpha", "Album One",
                               "2020", "1/2", 1500, 0x31));
        using namespace muzaiten::domain;
        using namespace muzaiten::musicdata;
        const auto generation = GenerationId::parse(fx.coreGeneration);
        NT_VERIFY(generation.has_value());
        const AppPaths::Profile profile{fx.stateRoot, fx.dataDir, fx.stateDir,
                                      joinPath(fx.stateRoot, std::string("cache")), joinPath(fx.stateRoot, std::string("config"))};
        const auto pair = HistoryPath::checked(profile, *generation);
        NT_VERIFY(pair.has_value());
        std::optional<CoreResult<void>> opened;
        DomainCoordinator owner(*pair, DomainOpen::ExistingPair, [&](auto result) { opened = std::move(result); });
        NT_VERIFY(nt::waitFor([&] { return opened.has_value(); }, 5000));
        NT_VERIFY(opened->has_value());
        auto submit = [&](muzaiten::domain::CoreCommand command) -> std::optional<CoreResult<CoreCommandOutcome>> {
            auto outcome = std::make_shared<std::optional<CoreResult<CoreCommandOutcome>>>();
            if (!owner.submit({}, std::move(command), [outcome](auto result) { *outcome = std::move(result); }))
                return std::nullopt;
            if (!nt::waitFor([&] { return outcome->has_value(); }, 5000)) return std::nullopt;
            return std::move(*outcome);
        };
        const auto recording = TypeId::mint("recording").format();
        const auto listing = TypeId::mint("listing").format();
        auto rec = object();
        setMember(rec, "id", stringValue(recording));
        setMember(rec, "title", stringValue("Route blocked fixture"));
        auto locator = object();
        setMember(locator, "id", stringValue(listing));
        setMember(locator, "service", stringValue("fixture-service"));
        setMember(locator, "key", stringValue("track"));
        setMember(locator, "scope", stringValue("public"));
        AdmitCatalogue batch;
        batch.carrier = Carrier::Mhm;
        batch.records = {{RecordKind::Recording, encodeRecord(rec)}, {RecordKind::Listing, encodeRecord(locator)}};
        const auto admitted = submit({"playlist-route-recording", std::move(batch), {}});
        NT_VERIFY2(admitted && *admitted, admitted && !admitted->has_value() ? admitted->error().detail.c_str() : "Missing route admission reply");
        auto body = object();
        auto display = object();
        setMember(display, "title", stringValue("Route blocked fixture"));
        setMember(body, "display", std::move(display));
        setMember(body, "text", stringValue("Imported route fixture"));
        setMember(body, "recording", stringValue(recording));
        setMember(body, "bound_to", stringValue(listing));
        setMember(body, "status", stringValue("resolved"));
        CreatePlaylist create;
        create.name = "Route blocked";
        create.occurrences = {{encodeRecord(body)}};
        const auto created = submit({"playlist-route-fixture", PlaylistCommand{create}, {}});
        NT_VERIFY2(created && *created, created && !created->has_value() ? created->error().detail.c_str() : "Missing playlist create reply");
        NT_VERIFY((*created)->playlistId.has_value());
        blockedPlaylist = std::string(*(*created)->playlistId);
        blockedRecording = std::string(recording);
        bool closed = false;
        owner.close([&] { closed = true; });
        NT_VERIFY(nt::waitFor([&] { return closed; }, 5000));

    } else {
        NT_VERIFY(copyFileOverwrite(fx.track1Path, duplicate));
        Database db("playlist-resolution-fixture");
        NT_VERIFY(db.open(joinPath(fx.dataDir, std::string("library.sqlite"))));
        Track track = db.trackForPath(fx.track1Path);
        track.path = duplicate;
        track.filename = std::filesystem::path(duplicate).filename().string();
        NT_VERIFY(db.upsertTrack(track));
        PlaylistDatabase playlists("playlist-missing-fixture");
        NT_VERIFY(playlists.open(joinPath(fx.dataDir, std::string("playlists.sqlite"))));
        missingId = playlists.createPlaylist("Missing fixture");
        NT_VERIFY(missingId > 0);
        PlaylistItem item;
        item.status = PlaylistItemStatus::Missing;
        item.titleSnapshot = "Lost recording";
        item.sourceText = "Imported lost recording";
        NT_VERIFY(playlists.addItem(missingId, item) > 0);
    }

    // The same parser and matcher handle pasted rows and the URL fetcher's JSON output.
    const std::string bin = joinPath(fx.tempDir.path(), std::string("bin"));
    NT_VERIFY(mkpath(bin));
    LocalFile yt(joinPath(bin, std::string("yt-dlp")));
    NT_VERIFY(yt.open(OpenWriteOnly));
    const std::string fakeFetch = fmtArg1(
        "#!/bin/sh\nprintf '%s\\n' '{\"id\":\"fixture\",\"title\":\"%1\",\"artist\":\"Artist Alpha\","
        "\"playlist_title\":\"URL fixture\"}'\n", title);
    NT_COMPARE(yt.write(fakeFetch), fakeFetch.size());
    yt.close();
    NT_VERIFY(yt.setPermissions(0700));
    const auto previousPath = getEnvVal("PATH");
    const auto restorePath = nt::makeScopeGuard([&] { setEnvStr("PATH", previousPath); });
    setEnvStr("PATH", bin + ":" + previousPath.str());

    NT_VERIFY(fx.start());
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {{std::string("client_id"), std::string("resolution-fixture")},
                                       {std::string("access_tier"), std::string("admin")}}), std::string("ok")));
    const auto ok = [](const Json &reply) { return jBool(reply, std::string("ok")); };
    if (core) {
        NT_VERIFY(ok(client.request(std::string("library-scan-start"))));
        NT_VERIFY(nt::waitFor([&] {
            const auto status = client.request(std::string("library-scan-status"));
            return ok(status) && !jBool(status, std::string("running")) && jVal(status, std::string("last_outcome")).is_object();
        }, 15000));
        const auto blocked = client.request(std::string("playlist-tracks"), {{std::string("core_id"), blockedPlaylist}});
        NT_VERIFY2(ok(blocked), std::string(jDump(blocked, 2)).c_str());
        const auto item = asObj(jArr(blocked, std::string("items")).front());
        NT_COMPARE(jStr(item, std::string("source_text")), std::string("Imported route fixture"));
        NT_COMPARE(jStr(item, std::string("recording_id")), blockedRecording);
        const auto issue = jObj(item, std::string("route_issue"));
        NT_COMPARE(jStr(issue, std::string("kind")), std::string("no_provider"));
        NT_VERIFY(!jStr(issue, std::string("message")).empty());
        const auto removed = client.request(std::string("playlist-remove-missing"), {{std::string("core_id"), blockedPlaylist}});
        NT_VERIFY(ok(removed));
        NT_COMPARE(jInt(removed, std::string("removed")), 1);
        NT_VERIFY(ok(client.request(std::string("playlist-undo"), {{std::string("core_id"), blockedPlaylist}})));
    }

    // A nonempty playlist without playable rows cannot replace the queue or its source.
    {
        const auto create = [&](const std::string &name, Json paths) {
            return client.request(std::string("playlist-create"), {{std::string("name"), name}, {std::string("paths"), paths}});
        };
        const auto sync = [&](const Json &target) {
            const auto key = core ? std::string("core_id") : std::string("playlist_id");
            return client.request(std::string("queue-playlist-sync"),
                                  {{std::string("direction"), std::string("playlist_to_queue")}, {key, jVal(target, core ? std::string("core_id") : std::string("id"))}});
        };
        const auto source = create("Playable", Json::array({fx.track1Path, fx.track1Path}));
        const auto empty = create(std::string("Empty"), Json::array());
        NT_VERIFY(ok(source) && ok(empty));
        NT_COMPARE(jInt(sync(source), std::string("track_count"), -1), 2);
        const auto before = client.request(std::string("sync"));
        const auto link = client.request(std::string("queue-playlist-diff"));
        NT_VERIFY(ok(before) && ok(link));
        const auto refused = sync({{std::string("core_id"), blockedPlaylist}, {std::string("id"), missingId}});
        NT_VERIFY(!ok(refused));
        NT_COMPARE(jStr(refused, std::string("code")), std::string("unplayable-playlist"));
        const auto after = client.request(std::string("sync"));
        for (const auto &key : {std::string("tracks"), std::string("index"), std::string("revision")})
            NT_COMPARE(jDump(jVal(after, key)), jDump(Json(jVal(before, key))));
        NT_COMPARE(jDump(jVal(client.request(std::string("queue-playlist-diff")), std::string("diff_token"))), jDump(Json(jVal(link, std::string("diff_token")))));
        NT_COMPARE(jInt(sync(empty), std::string("track_count"), -1), 0);
        NT_VERIFY(jArr(client.request(std::string("queue")), std::string("tracks")).empty());
    }

    const Json viaUrl = client.request(std::string("playlist-import-file"), {
        {std::string("url"), std::string("https://music.youtube.com/playlist?list=PLtestfixture")}, {std::string("dry_run"), true}});
    NT_VERIFY2(ok(viaUrl), std::string(jDump(viaUrl, 2)).c_str());
    NT_COMPARE(jStr(viaUrl, std::string("name")), std::string("URL fixture"));
    NT_COMPARE(jInt(viaUrl, std::string("total_entries")), 1);

    const auto makeLine = [](std::string name, std::string artist = {}, std::string comment = {}) {
        return std::string(jDump(Json::object({
            {std::string("title"), name}, {std::string("artist"), artist}, {std::string("comment"), comment},
        })));
    };
    const std::string duplicateLine = makeLine(title, std::string("Artist Alpha"));
    const std::string input = joinVec({
        R"({"playlist":{"name":"Review fixture","comment":"Import comment"}})",
        makeLine("Qzxv NoSuchRecording", {}, "Original note"),
        duplicateLine, makeLine(approximate), duplicateLine, duplicateLine,
    }, "\n");
    const auto preview = client.request(std::string("playlist-import-file"), {{std::string("text"), input}, {std::string("dry_run"), true}});
    NT_VERIFY2(ok(preview), std::string(jDump(preview, 2)).c_str());
    const auto rows = jArr(preview, std::string("entries"));
    NT_COMPARE(rows.size(), 5);
    NT_COMPARE(jStr(asObj(rows.at(0)), std::string("status")), std::string("pending"));
    NT_COMPARE(jStr(asObj(rows.at(1)), std::string("status")), std::string("multi_match"));
    NT_COMPARE(jStr(asObj(rows.at(2)), std::string("status")), std::string("approximate"));
    const auto score = jInt(asObj(rows.at(2)), std::string("score"));
    NT_VERIFY(score > 0 && score < 100);
    const auto candidates = jArr(asObj(rows.at(1)), std::string("candidates"));
    NT_COMPARE(candidates.size(), 2);
    const std::string chosen = jStr(asObj(candidates.back()), std::string("path"));
    NT_VERIFY(!chosen.empty());
    const auto committed = client.request(std::string("playlist-import-file"), {
        {std::string("preview_token"), jVal(preview, std::string("preview_token"))},
        {std::string("overrides"), Json::array({
            Json::object({{std::string("index"), 1}, {std::string("action"), std::string("keep")}}),
            Json::object({{std::string("index"), 3}, {std::string("action"), std::string("select")}, {std::string("path"), chosen}}),
            Json::object({{std::string("index"), 4}, {std::string("action"), std::string("clear")}}),
        })},
    });
    NT_VERIFY2(ok(committed), std::string(jDump(committed, 2)).c_str());
    NT_COMPARE(jInt(committed, std::string("imported_count")), 5);
    const Json playlist = core ? Json::object({{std::string("core_id"), jVal(committed, std::string("core_id"))}})
        : Json::object({{std::string("id"), jVal(committed, std::string("playlist_id"))}});
    const auto request = [&](const std::string &command, const Json &extra = {}) {
        auto args = playlist;
        for (auto it = extra.begin(); it != extra.end(); ++it) args[it.key()] = it.value();
        return client.request(command, args);
    };
    const auto tracks = [&] { return jArr(request(std::string("playlist-tracks")), std::string("items")); };
    const auto first = request(std::string("playlist-tracks"));
    NT_COMPARE(jStr(jObj(first, std::string("playlist")), std::string("comment")), std::string("Import comment"));
    const auto items = jArr(first, std::string("items"));
    NT_COMPARE(items.size(), 5);
    const std::vector<std::string> statuses{std::string("pending"), std::string("multi_match"), std::string("approximate"), std::string("matched"), std::string("pending")};
    for (std::size_t i = 0; i < items.size(); ++i) {
        const auto item = asObj(items.at(i));
        NT_COMPARE(jStr(item, std::string("status")), statuses.at(i));
        NT_VERIFY(!jStr(item, std::string("source_text")).empty());
        NT_VERIFY(jVal(item, std::string("route_issue")).is_object());
        NT_VERIFY(jVal(item, std::string("recording_id")).is_string());
    }
    const auto selected = asObj(items.at(3));
    NT_COMPARE(jStr(jObj(selected, std::string("track")), std::string("path")), chosen);
    NT_COMPARE(jStr(asObj(items.at(0)), std::string("comment")), std::string("Original note"));
    NT_COMPARE(jArr(asObj(items.at(1)), std::string("candidates")).size(), 2);
    NT_COMPARE(jArr(asObj(items.at(4)), std::string("candidates")).size(), 2);
    NT_COMPARE(jStr(jObj(asObj(items.at(4)), std::string("track")), std::string("path")), std::string{});
    if (core) NT_VERIFY(!jStr(selected, std::string("recording_id")).empty());

    NT_VERIFY(!ok(request(std::string("playlist-undo"))));
    const auto resolved = request(std::string("playlist-resolve-multi-matches"));
    NT_VERIFY2(ok(resolved), std::string(jDump(resolved, 2)).c_str());
    NT_COMPARE(jInt(resolved, std::string("resolved")), 1);
    NT_COMPARE(jStr(asObj(tracks().at(1)), std::string("status")), std::string("approximate"));
    const auto update = request(std::string("playlist-edit-match"), {{std::string("index"), 0}, {std::string("path"), chosen}});
    NT_VERIFY2(ok(update), std::string(jDump(update, 2)).c_str());
    const auto replace = asObj(tracks().at(0));
    NT_COMPARE(jStr(replace, std::string("status")), std::string("matched"));
    NT_COMPARE(jDump(jVal(replace, std::string("source_text"))), jDump(Json(jVal(asObj(items.at(0)), std::string("source_text")))));
    NT_VERIFY(ok(request(std::string("playlist-edit-comment"), {{std::string("comment"), std::string("Updated playlist")}})));
    Json itemTarget = core ? Json::object({{std::string("occurrence_id"), jVal(replace, std::string("occurrence_id"))}})
        : Json::object({{std::string("item_id"), jVal(replace, std::string("item_id"))}});
    auto comment = itemTarget;
    comment[std::string("comment")] = std::string("Updated item");
    NT_VERIFY(ok(request(std::string("playlist-edit-comment"), comment)));
    NT_COMPARE(jStr(asObj(tracks().at(0)), std::string("comment")), std::string("Updated item"));
    NT_COMPARE(jStr(jObj(request(std::string("playlist-tracks")), std::string("playlist")), std::string("comment")),
             std::string("Updated playlist"));

    const auto removed = request(std::string("playlist-remove-duplicates"));
    NT_VERIFY2(ok(removed), std::string(jDump(removed, 2)).c_str());
    NT_VERIFY(jInt(removed, std::string("removed")) > 0);
    const auto deduped = tracks().size();
    NT_VERIFY(ok(request(std::string("playlist-undo"))));
    NT_COMPARE(tracks().size(), 5);
    NT_VERIFY(ok(request(std::string("playlist-redo"))));
    NT_COMPARE(tracks().size(), deduped);
    auto clear = itemTarget;
    clear[std::string("clear")] = true;
    NT_VERIFY(ok(request(std::string("playlist-edit-match"), clear)));
    NT_COMPARE(jStr(asObj(tracks().at(0)), std::string("status")), std::string("pending"));
    NT_VERIFY(ok(request(std::string("playlist-undo"))));
    NT_COMPARE(jStr(asObj(tracks().at(0)), std::string("status")), std::string("matched"));
    NT_VERIFY(ok(request(std::string("playlist-redo"))));
    NT_COMPARE(jStr(asObj(tracks().at(0)), std::string("status")), std::string("pending"));
    if (!core) {
        auto missing = client.request(std::string("playlist-remove-missing"), {{std::string("id"), missingId}});
        NT_VERIFY(ok(missing));
        NT_COMPARE(jInt(missing, std::string("removed")), 1);
        NT_VERIFY(ok(client.request(std::string("playlist-undo"), {{std::string("id"), missingId}})));
        NT_COMPARE(jStr(asObj(jArr(client.request(std::string("playlist-tracks"), {{std::string("id"), missingId}}), std::string("items")).at(0)), std::string("status")), std::string("missing"));
    }

    if (core) {
        const Json gen{{std::string("store_generation"), fx.coreGeneration}};
        auto matches = gen;
        matches[std::string("recording")] = blockedRecording;
        const auto offers = client.request(std::string("portable-matches"), matches);
        NT_VERIFY2(ok(offers), std::string(jDump(offers, 2)).c_str());
        NT_VERIFY(jVal(offers, std::string("matches")).is_array());
        std::string portablePath;
        for (const auto &format : {std::string("mzt"), std::string("mhm"), std::string("mlb")}) {
            const auto path = joinPath(fx.tempDir.path(), std::string("exchange.") + format);
            auto args = gen;
            args[std::string("file")] = path;
            args[std::string("format")] = format;
            if (format == std::string("mzt")) {
                args[std::string("selection")] = jVal(playlist, std::string("core_id"));
                portablePath = path;
            }
            const auto exported = client.request(std::string("portable-export"), args);
            NT_VERIFY2(ok(exported), std::string(jDump(exported, 2)).c_str());
            NT_VERIFY(fileSize64(path) > 0);
        }
        auto prepare = gen;
        prepare[std::string("ancestors")] = 0;
        const auto staged = client.request(std::string("portable-prepare"), prepare);
        NT_VERIFY2(ok(staged), std::string(jDump(staged, 2)).c_str());
        const auto payload = joinPath(jStr(staged, std::string("stage")), std::string("0"));
        NT_VERIFY(copyFileOverwrite(portablePath, payload));
        NT_VERIFY(chmodFile(payload, 0600));
        auto transfer = gen;
        transfer[std::string("operation")] = jVal(staged, std::string("operation"));
        const auto imported = client.request(std::string("portable-import"), transfer);
        NT_VERIFY2(ok(imported), std::string(jDump(imported, 2)).c_str());
        NT_VERIFY(!nt::fileExists(payload));
    }

    for (const auto &format : {std::string("csv"), std::string("m3u8")}) {
        const auto dest = joinPath(fx.tempDir.path(), std::string("out.") + format);
        NT_VERIFY(ok(request(std::string("playlist-export"), {{std::string("path"), dest}, {std::string("format"), format}})));
        LocalFile file(dest);
        NT_VERIFY(file.open(OpenReadOnly));
        const auto output = file.readAll();
        if (format == std::string("csv")) {
            NT_VERIFY(output.contains("source_text"));
            NT_VERIFY(output.contains("Updated item"));
            NT_VERIFY(output.contains("Qzxv NoSuchRecording"));
        } else {
            NT_VERIFY(output.starts_with("#EXTM3U\n"));
            NT_VERIFY(!output.contains("Qzxv NoSuchRecording"));
        }
    }
}

void RuntimeIpcV2Test::slice2ParityLegacy()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seedSlice2Legacy(), "Failed to seed Slice 2 Legacy fixture");
    NT_VERIFY2(fx.start(), "Failed to start isolated Legacy muzaiten-runtime");

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {
        {std::string("client_id"), std::string("slice2-legacy-client")},
        {std::string("access_tier"), std::string("interactive")},
    }), std::string("ok")));

    JsonIpcClient diagClient;
    NT_VERIFY(diagClient.connectTo(fx.socketPath));
    NT_VERIFY(jBool(diagClient.request(std::string("hello"), {
        {std::string("client_id"), std::string("slice2-diag-client")},
        {std::string("access_tier"), std::string("diagnostic")},
    }), std::string("ok")));

    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({
            std::string("queue"), std::string("playlists"),
            std::string("library"), std::string("scrobble"),
        })},
    }), std::string("ok")));

    // 1. Dynamic queue status fields (both top-level & status.queue) + queue-load-more + active_jobs (idle)
    {
        const Json st = client.request(std::string("status"));
        NT_VERIFY(jBool(st, std::string("ok")));
        NT_COMPARE(jBool(st, std::string("dynamic_queue_has_more"), true), false);
        NT_COMPARE(jBool(st, std::string("dynamic_queue_loading"), true), false);
        NT_COMPARE(jBool(st, std::string("dynamic_queue_generated"), true), false);
        NT_COMPARE(jStr(st, std::string("queue_autoplay_source")), std::string{});
        NT_COMPARE(jBool(st, std::string("autoplay"), true), false);

        const Json qObj = jObj(st, std::string("queue"));
        NT_VERIFY(!qObj.empty());
        NT_COMPARE(jBool(qObj, std::string("dynamic_queue_has_more"), true), false);
        NT_COMPARE(jBool(qObj, std::string("dynamic_queue_loading"), true), false);
        NT_COMPARE(jBool(qObj, std::string("dynamic_queue_generated"), true), false);
        NT_COMPARE(jStr(qObj, std::string("queue_autoplay_source")), std::string{});
        NT_COMPARE(jBool(qObj, std::string("autoplay"), true), false);

        const Json jobs = jObj(st, std::string("active_jobs"));
        NT_VERIFY(!jobs.empty());
        NT_COMPARE(jBool(jobs, std::string("scan_running"), true), false);
        NT_COMPARE(jStr(jobs, std::string("scan_text")), std::string{});
        NT_COMPARE(jDouble(jobs, std::string("scan_progress"), 0.0), -1.0);
        NT_COMPARE(jBool(jobs, std::string("backfill_running"), true), false);
        NT_COMPARE(jStr(jobs, std::string("backfill_text")), std::string{});
        NT_COMPARE(jDouble(jobs, std::string("backfill_progress"), 0.0), -1.0);
        NT_COMPARE(jBool(jobs, std::string("analysis_running"), true), false);
        NT_COMPARE(jStr(jobs, std::string("analysis_text")), std::string{});
        NT_COMPARE(jDouble(jobs, std::string("analysis_progress"), 0.0), -1.0);

        const Json apOn = client.request(std::string("queue-set-autoplay"), {
            {std::string("enabled"), true},
        });
        NT_VERIFY(jBool(apOn, std::string("ok")));
        NT_COMPARE(jBool(jObj(jObj(apOn, std::string("status")), std::string("queue")), std::string("autoplay")), true);
        NT_VERIFY(jBool(client.request(std::string("queue-set-autoplay"), {{std::string("enabled"), false}}), std::string("ok")));

        const Json loadMore = client.request(std::string("queue-load-more"));
        NT_VERIFY(jBool(loadMore, std::string("ok")));
        NT_COMPARE(jBool(loadMore, std::string("has_more"), true), false);
        NT_COMPARE(jBool(loadMore, std::string("loading"), true), false);
        NT_COMPARE(jBool(loadMore, std::string("generated"), true), false);
        NT_COMPARE(jStr(loadMore, std::string("queue_autoplay_source")), std::string{});

        // Policy check: diagnostic tier cannot call mutating queue-load-more or queue-playlist-sync.
        NT_COMPARE(jBool(diagClient.request(std::string("queue-load-more")), std::string("ok")), false);
        NT_COMPARE(jBool(diagClient.request(std::string("queue-playlist-sync"), {
            {std::string("direction"), std::string("playlist_to_queue")},
        }), std::string("ok")), false);
    }

    // 2. queue-playlist-diff & queue-playlist-sync + queue-move + playlist-remove/reorder-items (Legacy)
    {
        // Unlinked queue -> no-linked-playlist error
        const Json noLinkDiff = client.request(std::string("queue-playlist-diff"));
        NT_COMPARE(jBool(noLinkDiff, std::string("ok")), false);
        NT_COMPARE(jStr(noLinkDiff, std::string("error")), std::string("no-linked-playlist"));
        NT_VERIFY(!jStr(noLinkDiff, std::string("message")).empty());

        const Json noLinkSync = client.request(std::string("queue-playlist-sync"), {
            {std::string("direction"), std::string("queue_to_playlist")},
        });
        NT_COMPARE(jBool(noLinkSync, std::string("ok")), false);
        NT_COMPARE(jStr(noLinkSync, std::string("error")), std::string("no-linked-playlist"));

        // Create playlist with [t1, t2, t3] and test playlist-reorder-items & playlist-remove-items
        const Json plCreate = client.request(std::string("playlist-create"), {
            {std::string("name"), std::string("Sync List")},
            {std::string("paths"), Json::array({fx.track1Path, fx.track2Path, fx.track3Path})},
        });
        NT_VERIFY(jBool(plCreate, std::string("ok")));
        const std::int64_t plId = jInt64(plCreate, std::string("id"));
        NT_VERIFY(plId > 0);

        const Json plItems1 = client.request(std::string("playlist-tracks"), {{std::string("id"), plId}});
        NT_VERIFY(jBool(plItems1, std::string("ok")));
        const Json arr1 = jArr(plItems1, std::string("items"));
        NT_COMPARE(arr1.size(), 3);
        const std::int64_t item0 = jInt64(asObj(arr1.at(0)), std::string("item_id"));
        const std::int64_t item1 = jInt64(asObj(arr1.at(1)), std::string("item_id"));
        const std::int64_t item2 = jInt64(asObj(arr1.at(2)), std::string("item_id"));

        // Reorder to [item1, item0, item2] then remove item2 -> leaves [t2, t1]
        const Json plReorder = client.request(std::string("playlist-reorder-items"), {
            {std::string("id"), plId},
            {std::string("item_ids"), Json::array({item1, item0, item2})},
        });
        NT_VERIFY(jBool(plReorder, std::string("ok")));
        const Json plRem = client.request(std::string("playlist-remove-items"), {
            {std::string("id"), plId},
            {std::string("item_ids"), Json::array({item2})},
        });
        NT_VERIFY(jBool(plRem, std::string("ok")));
        NT_COMPARE(jInt(plRem, std::string("removed")), 1);

        // Play playlist -> links queue to plId with [t2, t1]
        NT_VERIFY(jBool(client.request(std::string("playlist-play"), {
            {std::string("id"), plId},
            {std::string("index"), 0},
        }), std::string("ok")));

        // In-sync diff (using linked fallback)
        const Json diffSync = client.request(std::string("queue-playlist-diff"));
        NT_VERIFY2(jBool(diffSync, std::string("ok")),
                 std::string(jDump(diffSync)).c_str());
        NT_COMPARE(jInt64(diffSync, std::string("playlist_id")), plId);
        NT_COMPARE(jStr(diffSync, std::string("playlist_name")), std::string("Sync List"));
        NT_COMPARE(jBool(diffSync, std::string("has_diff")), false);
        NT_COMPARE(jInt(diffSync, std::string("added_count")), 0);
        NT_COMPARE(jInt(diffSync, std::string("removed_count")), 0);
        NT_COMPARE(jBool(diffSync, std::string("reordered")), false);
        NT_COMPARE(jArr(diffSync, std::string("entries")).size(), 2);
        NT_COMPARE(jStr(asObj(jArr(diffSync, std::string("entries")).at(0)), std::string("op")),
                 std::string("keep"));

        // Diagnostic tier can also call read-only queue-playlist-diff
        NT_VERIFY(jBool(diagClient.request(std::string("queue-playlist-diff")), std::string("ok")));

        // Reorder live queue with queue-move: move row 1 (t1) before_start -> [t1, t2]
        NT_VERIFY(jBool(client.request(std::string("queue-move"), {
            {std::string("rows"), Json::array({1})},
            {std::string("before_start"), true},
        }), std::string("ok")));

        const Json diffReordered = client.request(std::string("queue-playlist-diff"));
        NT_VERIFY(jBool(diffReordered, std::string("ok")));
        NT_COMPARE(jBool(diffReordered, std::string("has_diff")), true);
        NT_COMPARE(jBool(diffReordered, std::string("reordered")), true);
        NT_VERIFY(!jStr(diffReordered, std::string("summary")).empty());

        // Add t4 and remove row 1 (t2) -> queue is [t1, t4] vs playlist [t2, t1]
        NT_VERIFY(jBool(client.request(std::string("queue-append"), {
            {std::string("paths"), Json::array({fx.track4Path})},
        }), std::string("ok")));
        NT_VERIFY(jBool(client.request(std::string("queue-remove"), {
            {std::string("rows"), Json::array({1})},
        }), std::string("ok")));

        const Json diffMixed = client.request(std::string("queue-playlist-diff"));
        NT_VERIFY(jBool(diffMixed, std::string("ok")));
        NT_COMPARE(jBool(diffMixed, std::string("has_diff")), true);
        NT_COMPARE(jInt(diffMixed, std::string("added_count")), 1);
        NT_COMPARE(jInt(diffMixed, std::string("removed_count")), 1);
        NT_COMPARE(jArr(diffMixed, std::string("added")).size(), 1);
        NT_COMPARE(jStr(asObj(jArr(diffMixed, std::string("added")).at(0)), std::string("title")),
                 std::string("Solstice"));
        NT_COMPARE(jArr(diffMixed, std::string("removed")).size(), 1);
        NT_COMPARE(jStr(asObj(jArr(diffMixed, std::string("removed")).at(0)), std::string("title")),
                 std::string("Nocturne"));

        // Sync playlist_to_queue -> resets queue back to [t2, t1], preserves linked playlist, emits queue delta
        subscriber.clearEvents();
        const Json syncP2Q = client.request(std::string("queue-playlist-sync"), {
            {std::string("direction"), std::string("playlist_to_queue")},
        });
        NT_VERIFY2(jBool(syncP2Q, std::string("ok")),
                 std::string(jDump(syncP2Q)).c_str());
        NT_COMPARE(jInt64(syncP2Q, std::string("playlist_id")), plId);
        NT_COMPARE(jStr(syncP2Q, std::string("direction")), std::string("playlist_to_queue"));
        NT_COMPARE(jInt(syncP2Q, std::string("track_count")), 2);
        NT_COMPARE(jInt64(jObj(jObj(syncP2Q, "status"), "queue_source"), "playlist_id"), plId);
        NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
            return jStr(ev, std::string("domain")) == std::string("queue");
        }, 5000));
        NT_COMPARE(jBool(client.request(std::string("queue-playlist-diff")), std::string("has_diff")), false);

        // Mutate queue and sync queue_to_playlist -> updates playlist to [t2, t1, t4], emits playlists delta
        NT_VERIFY(jBool(client.request(std::string("queue-append"), {
            {std::string("paths"), Json::array({fx.track4Path})},
        }), std::string("ok")));
        subscriber.clearEvents();
        const Json syncQ2P = client.request(std::string("queue-playlist-sync"), {
            {std::string("direction"), std::string("queue_to_playlist")},
        });
        NT_VERIFY2(jBool(syncQ2P, std::string("ok")),
                 std::string(jDump(syncQ2P)).c_str());
        NT_COMPARE(jInt64(syncQ2P, std::string("playlist_id")), plId);
        NT_COMPARE(jStr(syncQ2P, std::string("direction")), std::string("queue_to_playlist"));
        NT_COMPARE(jInt(syncQ2P, std::string("track_count")), 3);
        NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
            return jStr(ev, std::string("domain")) == std::string("playlists");
        }, 5000));
        NT_COMPARE(jInt(client.request(std::string("playlist-tracks"), {{std::string("id"), plId}}), std::string("total_count")), 3);
        NT_COMPARE(jBool(client.request(std::string("queue-playlist-diff")), std::string("has_diff")), false);
    }

    // 3. All 6 group_modes, filter (before slicing, limit: 0), and library-albums sort + sort_desc (Legacy)
    {
        struct ModeCase {
            const char *mode;
            const char *expectedGroup;
            int expectedAlbums;
            int expectedTracks;
        };
        const ModeCase cases[] = {
            {"album_artist", "Artist Alpha", 1, 3},
            {"album_artist_combined", "Artist Beta", 1, 1},
            {"track_artist", "Soloist One", 1, 2},
            {"genre", "Classical", 1, 1},
            {"year", "2019", 1, 1},
            {"composer", "Clara Schumann", 1, 2},
        };
        for (const ModeCase &c : cases) {
            const std::string modeStr = std::string(c.mode);
            const std::string groupStr = std::string(c.expectedGroup);
            const Json artistsRep = client.request(std::string("library-artists"), {
                {std::string("group_mode"), modeStr},
                {std::string("limit"), 0},
            });
            NT_VERIFY2(jBool(artistsRep, std::string("ok")), c.mode);
            bool foundGroup = false;
            std::string selKey;
            for (const auto &v : jArr(artistsRep, std::string("artists"))) {
                const Json obj = asObj(v);
                if (jStr(obj, std::string("name")) == groupStr) {
                    foundGroup = true;
                    selKey = jStr(obj, std::string("selection_key"));
                    break;
                }
            }
            NT_VERIFY2(foundGroup, std::string(("Missing group " + groupStr + " in mode " + modeStr)).c_str());

            const Json albumsRep = client.request(std::string("library-albums"), {
                {std::string("group_mode"), modeStr},
                {std::string("artist"), selKey},
                {std::string("limit"), 0},
            });
            NT_VERIFY(jBool(albumsRep, std::string("ok")));
            NT_COMPARE(jInt(albumsRep, std::string("total_count")), c.expectedAlbums);

            const Json tracksRep = client.request(std::string("library-tracks"), {
                {std::string("group_mode"), modeStr},
                {std::string("artist"), selKey},
                {std::string("limit"), 0},
            });
            NT_VERIFY(jBool(tracksRep, std::string("ok")));
            NT_COMPARE(jInt(tracksRep, std::string("total_count")), c.expectedTracks);
        }

        // Filter applied before offset/limit slicing with limit: 0 unbounded
        const Json artFiltered = client.request(std::string("library-artists"), {
            {std::string("group_mode"), std::string("composer")},
            {std::string("filter"), std::string("schumann")},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(artFiltered, std::string("ok")));
        NT_COMPARE(jInt(artFiltered, std::string("total_count")), 1);
        NT_COMPARE(jBool(artFiltered, std::string("has_more")), false);

        const Json albFiltered = client.request(std::string("library-albums"), {
            {std::string("filter"), std::string("alpha night")},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(albFiltered, std::string("ok")));
        NT_COMPARE(jInt(albFiltered, std::string("total_count")), 1);
        NT_COMPARE(jStr(asObj(jArr(albFiltered, std::string("albums")).at(0)), std::string("title")),
                 std::string("Alpha Night"));

        const Json trkFiltered = client.request(std::string("library-tracks"), {
            {std::string("filter"), std::string("nocturne")},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(trkFiltered, std::string("ok")));
        NT_COMPARE(jInt(trkFiltered, std::string("total_count")), 1);
        NT_COMPARE(jStr(asObj(jArr(trkFiltered, std::string("tracks")).at(0)), std::string("title")),
                 std::string("Nocturne"));

        // Album sort (all 6 keys + sort_desc false/true):
        // "Alpha Night": Artist Beta, 2019, mtime 1700009000, rating 95, tracks 1
        // "Zeta Dawn":   Artist Alpha, 2024, mtime 1700001000, rating 60, tracks 3
        struct SortCase {
            const char *sort;
            const char *firstAsc;
            const char *firstDesc;
        };
        const SortCase sortCases[] = {
            {"title", "Alpha Night", "Zeta Dawn"},
            {"year", "Alpha Night", "Zeta Dawn"},
            {"date", "Zeta Dawn", "Alpha Night"},
            {"artist", "Zeta Dawn", "Alpha Night"},
            {"rating", "Zeta Dawn", "Alpha Night"},
            {"track_count", "Alpha Night", "Zeta Dawn"},
        };
        for (const SortCase &sc : sortCases) {
            const Json asc = client.request(std::string("library-albums"), {
                {std::string("sort"), std::string(sc.sort)},
                {std::string("sort_desc"), false},
                {std::string("limit"), 0},
            });
            NT_VERIFY(jBool(asc, std::string("ok")));
            NT_COMPARE(jStr(asObj(jArr(asc, std::string("albums")).at(0)), std::string("title")),
                     std::string(sc.firstAsc));

            const Json desc = client.request(std::string("library-albums"), {
                {std::string("sort"), std::string(sc.sort)},
                {std::string("sort_desc"), true},
                {std::string("limit"), 0},
            });
            NT_VERIFY(jBool(desc, std::string("ok")));
            NT_COMPARE(jStr(asObj(jArr(desc, std::string("albums")).at(0)), std::string("title")),
                     std::string(sc.firstDesc));
        }
    }

    // 4. History pagination accuracy (total, offset, limit, has_more, rows)
    {
        const Json page0 = client.request(std::string("history-list"), {
            {std::string("offset"), 0},
            {std::string("limit"), 2},
        });
        NT_VERIFY(jBool(page0, std::string("ok")));
        const int total = jInt(page0, std::string("total"));
        NT_VERIFY2(total >= 3, std::string(("Expected >= 3 listens, got " + std::to_string(total))).c_str());
        NT_COMPARE(jInt(page0, std::string("total_listens")), total);
        NT_COMPARE(jInt(page0, std::string("offset")), 0);
        NT_COMPARE(jInt(page0, std::string("limit")), 2);
        NT_COMPARE(jBool(page0, std::string("has_more")), true);
        NT_COMPARE(jArr(page0, std::string("rows")).size(), 2);

        const Json lastPage = client.request(std::string("history-list"), {
            {std::string("offset"), total - 1},
            {std::string("limit"), 2},
        });
        NT_VERIFY(jBool(lastPage, std::string("ok")));
        NT_COMPARE(jInt(lastPage, std::string("total")), total);
        NT_COMPARE(jInt(lastPage, std::string("offset")), total - 1);
        NT_COMPARE(jBool(lastPage, std::string("has_more")), false);
        NT_COMPARE(jArr(lastPage, std::string("rows")).size(), 1);

        const Json pastEnd = client.request(std::string("history-list"), {
            {std::string("offset"), total + 5},
            {std::string("limit"), 2},
        });
        NT_VERIFY(jBool(pastEnd, std::string("ok")));
        NT_COMPARE(jInt(pastEnd, std::string("offset")), total);
        NT_COMPARE(jBool(pastEnd, std::string("has_more")), false);
        NT_COMPARE(jArr(pastEnd, std::string("rows")).size(), 0);

        const Json allHist = client.request(std::string("history-list"), {
            {std::string("offset"), 0},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allHist, std::string("ok")));
        NT_COMPARE(jArr(allHist, std::string("rows")).size(), total);
        NT_COMPARE(jBool(allHist, std::string("has_more")), false);
    }

    // Interactive tier cannot invoke administrative runtime-shutdown; administrative client can.
    NT_COMPARE(jBool(client.request(std::string("runtime-shutdown"), {{std::string("wait"), true}}), std::string("ok")), false);
    JsonIpcClient adminClient;
    NT_VERIFY(adminClient.connectTo(fx.socketPath));
    const Json shutdownRep = adminClient.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    adminClient.close();
    client.close();
    diagClient.close();
    subscriber.close();
}

void RuntimeIpcV2Test::slice2ParityCore()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seedSlice2Core(), "Failed to seed Slice 2 Core fixture");
    NT_VERIFY2(fx.start(), "Failed to start isolated Core muzaiten-runtime");

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {
        {std::string("client_id"), std::string("slice2-core-client")},
        {std::string("access_tier"), std::string("interactive")},
    }), std::string("ok")));

    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("queue"), std::string("playlists"), std::string("library")})},
    }), std::string("ok")));

    // Scan tracks into Core store.
    NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY2(nt::waitFor([&] {
        const Json st = client.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok"))
            && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object();
    }, 15000), "Core scan did not finish in time");

    // Rate tracks so album average/effective ratings have distinct values on Core (60 vs 95).
    for (const std::string &p : {fx.track1Path, fx.track2Path, fx.track3Path}) {
        const Json r = client.request(std::string("rate"), {
            {std::string("path"), p},
            {std::string("rating"), 60},
        });
        NT_VERIFY2(jBool(r, std::string("ok")),
                 std::string(jDump(r)).c_str());
    }
    {
        const Json r = client.request(std::string("rate"), {
            {std::string("path"), fx.track4Path},
            {std::string("rating"), 95},
        });
        NT_VERIFY2(jBool(r, std::string("ok")),
                 std::string(jDump(r)).c_str());
    }

    // 1. All 6 group_modes, filter, and album sort + sort_desc on Core store
    {
        struct ModeCase {
            const char *mode;
            const char *expectedGroup;
            int expectedAlbums;
            int expectedTracks;
        };
        const ModeCase cases[] = {
            {"album_artist", "Artist Alpha", 1, 3},
            {"album_artist_combined", "Artist Beta", 1, 1},
            {"track_artist", "Soloist One", 1, 2},
            {"genre", "Classical", 1, 1},
            {"year", "2019", 1, 1},
            {"composer", "Clara Schumann", 1, 2},
        };
        for (const ModeCase &c : cases) {
            const std::string modeStr = std::string(c.mode);
            const std::string groupStr = std::string(c.expectedGroup);
            const Json artistsRep = client.request(std::string("library-artists"), {
                {std::string("group_mode"), modeStr},
                {std::string("limit"), 0},
            });
            NT_VERIFY2(jBool(artistsRep, std::string("ok")), c.mode);
            bool foundGroup = false;
            std::string selKey;
            for (const auto &v : jArr(artistsRep, std::string("artists"))) {
                const Json obj = asObj(v);
                if (jStr(obj, std::string("name")) == groupStr) {
                    foundGroup = true;
                    selKey = jStr(obj, std::string("selection_key"));
                    break;
                }
            }
            NT_VERIFY2(foundGroup, std::string(("Core: missing group " + groupStr + " in mode " + modeStr)).c_str());

            const Json albumsRep = client.request(std::string("library-albums"), {
                {std::string("group_mode"), modeStr},
                {std::string("artist"), selKey},
                {std::string("limit"), 0},
            });
            NT_VERIFY(jBool(albumsRep, std::string("ok")));
            NT_COMPARE(jInt(albumsRep, std::string("total_count")), c.expectedAlbums);

            const Json tracksRep = client.request(std::string("library-tracks"), {
                {std::string("group_mode"), modeStr},
                {std::string("artist"), selKey},
                {std::string("limit"), 0},
            });
            NT_VERIFY(jBool(tracksRep, std::string("ok")));
            NT_COMPARE(jInt(tracksRep, std::string("total_count")), c.expectedTracks);
        }

        // Album sort on Core (title, year, artist, rating, track_count + sort_desc)
        struct SortCase {
            const char *sort;
            const char *firstAsc;
            const char *firstDesc;
        };
        const SortCase sortCases[] = {
            {"title", "Alpha Night", "Zeta Dawn"},
            {"year", "Alpha Night", "Zeta Dawn"},
            {"artist", "Zeta Dawn", "Alpha Night"},
            {"rating", "Zeta Dawn", "Alpha Night"},
            {"track_count", "Alpha Night", "Zeta Dawn"},
        };
        for (const SortCase &sc : sortCases) {
            const Json asc = client.request(std::string("library-albums"), {
                {std::string("sort"), std::string(sc.sort)},
                {std::string("sort_desc"), false},
                {std::string("limit"), 0},
            });
            NT_VERIFY(jBool(asc, std::string("ok")));
            NT_COMPARE(jStr(asObj(jArr(asc, std::string("albums")).at(0)), std::string("title")),
                     std::string(sc.firstAsc));

            const Json desc = client.request(std::string("library-albums"), {
                {std::string("sort"), std::string(sc.sort)},
                {std::string("sort_desc"), true},
                {std::string("limit"), 0},
            });
            NT_VERIFY(jBool(desc, std::string("ok")));
            NT_COMPARE(jStr(asObj(jArr(desc, std::string("albums")).at(0)), std::string("title")),
                     std::string(sc.firstDesc));
        }
    }

    // 2. Core playlist-reorder-items, playlist-remove-items, queue-playlist-diff, and queue-playlist-sync
    {
        const Json plCreate = client.request(std::string("playlist-create"), {
            {std::string("name"), std::string("Core Sync List")},
            {std::string("paths"), Json::array({fx.track1Path, fx.track2Path, fx.track3Path})},
        });
        NT_VERIFY2(jBool(plCreate, std::string("ok")),
                 std::string(jDump(plCreate)).c_str());
        const std::string plCoreId = jStr(plCreate, std::string("core_id"));
        NT_VERIFY(!plCoreId.empty());

        const Json plTracks1 = client.request(std::string("playlist-tracks"), {
            {std::string("core_id"), plCoreId},
        });
        NT_VERIFY(jBool(plTracks1, std::string("ok")));
        const std::int64_t plNumericId = jInt64(jObj(plTracks1, std::string("playlist")), std::string("id"));
        NT_VERIFY(plNumericId > 0);
        const Json items1 = jArr(plTracks1, std::string("items"));
        NT_COMPARE(items1.size(), 3);
        const std::string occ0 = jStr(asObj(items1.at(0)), std::string("occurrence_id"));
        const std::string occ1 = jStr(asObj(items1.at(1)), std::string("occurrence_id"));
        const std::string occ2 = jStr(asObj(items1.at(2)), std::string("occurrence_id"));

        // Reorder to [occ1, occ0, occ2] and remove occ2 -> leaves [t2, t1]
        NT_VERIFY(jBool(client.request(std::string("playlist-reorder-items"), {
            {std::string("core_id"), plCoreId},
            {std::string("occurrence_ids"), Json::array({occ1, occ0, occ2})},
        }), std::string("ok")));
        NT_VERIFY(jBool(client.request(std::string("playlist-remove-items"), {
            {std::string("core_id"), plCoreId},
            {std::string("occurrence_ids"), Json::array({occ2})},
        }), std::string("ok")));

        // Play playlist to link queue
        NT_VERIFY(jBool(client.request(std::string("playlist-play"), {
            {std::string("core_id"), plCoreId},
            {std::string("index"), 0},
        }), std::string("ok")));

        // In-sync diff
        const Json diffClean = client.request(std::string("queue-playlist-diff"));
        NT_VERIFY2(jBool(diffClean, std::string("ok")),
                 std::string(jDump(diffClean)).c_str());
        NT_COMPARE(jInt64(diffClean, std::string("playlist_id")), plNumericId);
        NT_COMPARE(jBool(diffClean, std::string("has_diff")), false);

        // Append t4 and reorder -> diff shows +1 and reordered
        NT_VERIFY(jBool(client.request(std::string("queue-append"), {
            {std::string("paths"), Json::array({fx.track4Path})},
        }), std::string("ok")));
        NT_VERIFY(jBool(client.request(std::string("queue-move"), {
            {std::string("rows"), Json::array({2})},
            {std::string("before_start"), true},
        }), std::string("ok")));

        const Json diffDirty = client.request(std::string("queue-playlist-diff"));
        NT_VERIFY(jBool(diffDirty, std::string("ok")));
        NT_COMPARE(jBool(diffDirty, std::string("has_diff")), true);
        NT_COMPARE(jInt(diffDirty, std::string("added_count")), 1);

        // Sync queue_to_playlist on Core
        subscriber.clearEvents();
        const Json syncQ2P = client.request(std::string("queue-playlist-sync"), {
            {std::string("direction"), std::string("queue_to_playlist")},
        });
        NT_VERIFY2(jBool(syncQ2P, std::string("ok")),
                 std::string(jDump(syncQ2P)).c_str());
        NT_COMPARE(jInt(syncQ2P, std::string("track_count")), 3);
        NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
            return jStr(ev, std::string("domain")) == std::string("playlists");
        }, 5000));
        const Json plAfter = client.request(std::string("playlist-tracks"), {
            {std::string("core_id"), plCoreId},
        });
        NT_COMPARE(jInt(plAfter, std::string("total_count")), 3);
        NT_COMPARE(jStr(jObj(asObj(jArr(plAfter, "items").at(0)), "track"), "title"),
                 std::string("Solstice"));
        NT_COMPARE(jBool(client.request(std::string("queue-playlist-diff")), std::string("has_diff")), false);

        // Remove row 0 from queue, then sync playlist_to_queue -> restores 3 tracks
        NT_VERIFY(jBool(client.request(std::string("queue-remove"), {
            {std::string("rows"), Json::array({0})},
        }), std::string("ok")));
        NT_COMPARE(jInt(client.request(std::string("queue-playlist-diff")), std::string("removed_count")), 1);
        subscriber.clearEvents();
        const Json syncP2Q = client.request(std::string("queue-playlist-sync"), {
            {std::string("direction"), std::string("playlist_to_queue")},
        });
        NT_VERIFY2(jBool(syncP2Q, std::string("ok")),
                 std::string(jDump(syncP2Q)).c_str());
        NT_COMPARE(jInt(syncP2Q, std::string("track_count")), 3);
        NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
            return jStr(ev, std::string("domain")) == std::string("queue");
        }, 5000));
        NT_COMPARE(jBool(client.request(std::string("queue-playlist-diff")), std::string("has_diff")), false);
    }

    // 3. Core history-list unbounded + offset pagination contract check
    {
        const Json coreHist = client.request(std::string("history-list"), {
            {std::string("offset"), 0},
            {std::string("limit"), 0},
        });
        NT_VERIFY2(jBool(coreHist, std::string("ok")),
                 std::string(jDump(coreHist)).c_str());
        const int coreTotal = jInt(coreHist, std::string("total"));
        NT_COMPARE(jInt(coreHist, std::string("total_listens")), coreTotal);
        NT_COMPARE(jArr(coreHist, std::string("rows")).size(), coreTotal);
        NT_COMPARE(jBool(coreHist, std::string("has_more")), false);
    }

    JsonIpcClient adminClient;
    NT_VERIFY(adminClient.connectTo(fx.socketPath));
    const Json shutdownRep = adminClient.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    adminClient.close();
    client.close();
    subscriber.close();
}


NT_MAIN(RuntimeIpcV2Test)

#include <any>
#include <sstream>
#define private public
#include "app/AppCore.h"
#include "runtime/QueueSession.h"
#undef private

#include "core/MediaRef.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionManifest.h"
#include "musicdata/TypeId.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "player/PlayerCore.h"
#include "runtime/RuntimeIpcV2.h"

#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <sys/stat.h>

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

using muzaiten::native::Json;

std::vector<std::string> splitNonEmptyLines(const std::string &text)
{
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start < text.size()) {
        const auto nl = text.find('\n', start);
        const std::size_t end = (nl == std::string::npos) ? text.size() : nl;
        if (end > start) {
            out.emplace_back(text.substr(start, end - start));
        }
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    return out;
}

} // namespace

class QueueAutoplayTest final {
public:
    NT_SUITE(QueueAutoplayTest)
        NT_CASE(manualSingleSeedPreservesOccurrenceAndPosition)
        NT_CASE(staleTailAndPlayNextCancelPreparedBatch)
        NT_CASE(repeatAndStopAfterFenceAutomaticWork)
        NT_CASE(looseFileAndUnknownCursorStayManual)
        NT_CASE(explicitRadioUsesTemporaryAutoplay)
        NT_CASE(mixedQueueUsesOnlyTheTailAccountAndHonorsPaging)
        NT_CASE(finiteEnqueueStaysAfterSelectionAcrossTimingAndInFlight)
        NT_CASE(finitePlayPlayNextDuplicatesEditsAndUndo)
        NT_CASE(finiteRepeatExpiredCursorRetryExhaustionAndStaleContext)
        NT_CASE(additiveActionsPreserveGeneratedSeparatorAndExactBoundary)
        NT_CASE(corruptPersistedAutoplayRunIsIgnored)
        NT_CASE(manifestRecommendationLabelValidation)
        NT_CASE(multiSourceMixedQueuePreferenceAndLabels)
        NT_CASE(perOccurrenceGeneratedProvenanceSurvivesRestartAndRejectsMalformedOrManual)
    NT_END_SUITE()

private:
    std::unique_ptr<nt::TempDir> root;
    std::unique_ptr<nt::RuntimeFixture> runtime;
    std::vector<Track> library;

    void start()
    {
        runtime = std::make_unique<nt::RuntimeFixture>();
        NT_VERIFY2(runtime->start(), runtime->startupError().c_str());
        auto &core = runtime->core();
        for (int i = 0; i < 18; ++i) {
            Track t;
            const std::string fname = "track-" + std::to_string(i) + ".flac";
            const std::string fpath = root->filePathString(fname);
            t.parentDir = root->pathString();
            t.filename = fname;
            t.path = fpath;
            t.artistName = t.albumArtistName = "Artist " + std::to_string(i);
            t.albumTitle = "Album " + std::to_string(i);
            t.title = "Song " + std::to_string(i);
            t.codec = "flac";
            t.durationMs = 180000;
            NT_VERIFY(nt::writeFile(fpath, ""));
            NT_VERIFY(core.database()->upsertTrack(t));
            library.push_back(t);
        }
        core.setRadioBatchSize(4);
    }

    Json load(const Json &args = Json::object())
    {
        return runtime->core().m_runtimeIpcV2->dispatch("queue-load-more", args, "test", 1).value();
    }

    std::string extensionMediaUri(const std::string &extensionId)
    {
        const std::string relDir = "data/extensions-data/" + extensionId;
        if (!root->mkpath(relDir)) return {};
        const auto mediaPath = root->filePath(relDir + "/track-0.flac");
        if (!nt::writeFile(mediaPath, "")) return {};
        return muzaiten::native::fileUrlFromLocalPath(mediaPath.string());
    }

public:
    void init()
    {
        root = std::make_unique<nt::TempDir>();
        NT_VERIFY(root->isValid());
        ::setenv("MUZAITEN_STATE_ROOT", root->pathString().c_str(), 1);
    }

    void cleanup()
    {
        runtime.reset();
        library.clear();
        root.reset();
    }

    void manualSingleSeedPreservesOccurrenceAndPosition()
    {
        start();
        auto &core = runtime->core();
        auto *player = core.player();
        NT_COMPARE(core.queueAutoplaySource(), std::string{});
        player->appendAndPlay(library[0]);
        player->backend()->seek(24000);
        const auto id = player->currentTrack().queueOccurrenceId;
        const auto playback = player->currentPlaybackSessionId();
        NT_VERIFY(!core.queueAutoplay());
        NT_COMPARE(core.queueAutoplaySource(), std::string("Local Radio"));
        const auto stBefore = core.ipcStatus();
        NT_VERIFY(stBefore.value("queue_can_generate", false));
        NT_COMPARE(stBefore["queue"].value("queue_autoplay_source", std::string()), std::string("Local Radio"));
        NT_VERIFY(!load({{"paging", true}}).value("loading", false));
        NT_COMPARE(player->queue().size(), std::size_t{1});
        const auto loadStart = load();
        NT_VERIFY(loadStart.value("loading", false));
        NT_COMPARE(loadStart.value("queue_autoplay_source", std::string()), std::string("Local Radio"));
        load();
        NT_TRY_VERIFY(!core.dynamicQueueLoading());
        NT_COMPARE(player->queue().size(), std::size_t{5});
        NT_COMPARE(player->currentTrack().queueOccurrenceId, id);
        NT_COMPARE(player->currentPlaybackSessionId(), playback);
        NT_COMPARE(player->backend()->position(), std::int64_t{24000});
        NT_COMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        NT_VERIFY(!player->radioActive());
        const auto &generated = core.m_queueSession->generatedOccurrenceIds();
        NT_VERIFY(!generated.contains(id));
        for (std::size_t i = 1; i < player->queue().size(); ++i) {
            const auto &row = player->queue()[i];
            NT_VERIFY(generated.contains(row.queueOccurrenceId));
            NT_VERIFY(row.path != library[0].path);
        }
        const Track firstPickTrack = player->queue()[1];
        const auto firstPick = firstPickTrack.queueOccurrenceId;
        // User-queueing a track with the same path as an existing generated pick
        // must keep is_generated scoped strictly per occurrence_id.
        core.submitQueueTracks({firstPickTrack}, AppCore::QueuePlacement::Append);
        NT_COMPARE(player->queue()[1].path, firstPickTrack.path);
        NT_VERIFY(!generated.contains(player->queue()[1].queueOccurrenceId));
        NT_COMPARE(player->queue()[2].queueOccurrenceId, firstPick);

        const auto queueResp = core.dispatchIpcCommand("queue", Json::object(), "test", 1);
        NT_COMPARE(queueResp.value("queue_autoplay_source", std::string()), std::string("Local Radio"));
        const auto &tracksJson = queueResp["tracks"];
        NT_COMPARE(tracksJson.size(), player->queue().size());
        NT_VERIFY(!tracksJson[0].value("is_generated", false));
        NT_VERIFY(!tracksJson[1].value("is_generated", false));
        NT_COMPARE(tracksJson[1].value("path", std::string()), firstPickTrack.path);
        NT_COMPARE(tracksJson[2].value("path", std::string()), firstPickTrack.path);
        NT_VERIFY(tracksJson[2].value("is_generated", false));
    }

    void staleTailAndPlayNextCancelPreparedBatch()
    {
        start();
        auto &core = runtime->core();
        auto *player = core.player();
        player->appendAndPlay(library[0]);
        core.requestMoreDynamicQueueTracks();
        NT_VERIFY(core.dynamicQueueLoading());
        player->appendTracks({library[1]});
        NT_TRY_VERIFY(!core.dynamicQueueLoading());
        NT_COMPARE(player->queue().size(), std::size_t{2});
        core.requestMoreDynamicQueueTracks();
        player->playTracksNext({library[2]});
        NT_TRY_VERIFY(!core.dynamicQueueLoading());
        NT_COMPARE(player->queue().size(), std::size_t{3});
        NT_COMPARE(player->queue()[1].path, library[2].path);
        NT_COMPARE(player->queue().back().path, library[1].path);
        core.setQueueAutoplay(true);
        NT_TRY_COMPARE(player->queue().size(), std::size_t{7});
        NT_COMPARE(player->queue()[1].path, library[2].path);
        NT_COMPARE(player->queue()[2].path, library[1].path);
    }

    void repeatAndStopAfterFenceAutomaticWork()
    {
        start();
        auto &core = runtime->core();
        auto *player = core.player();
        player->appendAndPlay(library[0]);
        core.setQueueAutoplay(true);
        NT_VERIFY(core.dynamicQueueLoading());
        player->setRepeatMode(RepeatMode::All);
        NT_TRY_VERIFY(!core.dynamicQueueLoading());
        NT_COMPARE(player->queue().size(), std::size_t{1});
        player->setRepeatMode(RepeatMode::Off);
        core.maybeTopUpDynamicQueue(0);
        NT_VERIFY(core.dynamicQueueLoading());
        player->armStopAfterCompletions(1);
        NT_TRY_VERIFY(!core.dynamicQueueLoading());
        NT_COMPARE(player->queue().size(), std::size_t{1});
        player->cancelStopAfter();
        NT_TRY_COMPARE(player->queue().size(), std::size_t{5});
    }

    void looseFileAndUnknownCursorStayManual()
    {
        start();
        auto &core = runtime->core();
        Track loose;
        loose.path = root->filePathString("loose.flac");
        core.player()->resetQueue({loose}, 0);
        NT_VERIFY(!core.queueCanGenerate());
        NT_VERIFY(!load().value("loading", false));
        core.player()->resetQueue({library[0]}, 0);
        core.player()->playAt(0);
        AppCore::DynamicQueueContinuation cont;
        cont.kind = "unknown";
        cont.nextCursor = nt::randomUuid();
        cont.tail = core.player()->queue()[0].queueOccurrenceId;
        core.m_dynamicQueueContinuation = cont;
        core.setQueueAutoplay(true);
        const auto serial = core.m_queueRequestSerial;
        NT_VERIFY(!load({{"paging", true}}).value("loading", false));
        NT_COMPARE(core.m_queueRequestSerial, serial);
        load();
        NT_COMPARE(core.m_queueRequestSerial, serial + 1);
    }

    void explicitRadioUsesTemporaryAutoplay()
    {
        start();
        auto &core = runtime->core();
        core.player()->appendAndPlay(library[0]);
        const auto id = core.player()->currentTrack().queueOccurrenceId;
        NT_VERIFY(core.startRadio(library[0].path));
        NT_VERIFY(core.queueAutoplay());
        core.setQueueAutoplay(false);
        NT_TRY_VERIFY(!core.radioLoading());
        NT_COMPARE(core.player()->currentTrack().queueOccurrenceId, id);
        NT_COMPARE(core.player()->queue().size(), std::size_t{4});
        for (std::size_t i = 1; i < core.player()->queue().size(); ++i)
            NT_VERIFY(core.m_queueSession->generatedOccurrenceIds().contains(
                core.player()->queue()[i].queueOccurrenceId));
        core.maybeTopUpRadioQueue();
        NT_VERIFY(!core.radioLoading());
        core.setQueueAutoplay(true);
        core.stopRadio();
        NT_VERIFY(!core.queueAutoplay());
    }

    void mixedQueueUsesOnlyTheTailAccountAndHonorsPaging()
    {
        const std::string id = "fixture.queue.radio";
        NT_VERIFY(root->mkpath("data/extensions"));
        const std::string scriptPath = root->filePathString("radio.py");
        NT_VERIFY(nt::writeFile(scriptPath, R"PY(#!/usr/bin/python3
import json, sys
owner, log = sys.argv[1:]
failed = False
def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)
for line in sys.stdin:
    m = json.loads(line)
    if m["type"] == "hello":
        send("hello", protocol_version=1, extension=dict(id=owner, version="1.0.0"), capabilities=m["granted"])
        send("request", id=1, method="connections.open", deadline_ms=4000, params=dict(account="fixture", name="Fixture"))
    elif m["type"] == "reply" and m["id"] == 1:
        context = {k: m["result"][k] for k in ("connection", "generation")}
        for cap in ("media.resolve", "catalogue"):
            send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif m["type"] == "request":
        method, rid, p = m["method"], m["id"], m.get("params", {})
        if method.startswith("radio."):
            with open(log, "a") as out:
                print(method, file=out)
        if method == "radio.start" and not failed:
            failed = True
            send("reply", id=rid, error=dict(context, code="upstream_unavailable"))
        elif method == "radio.start" and p["seed"] == dict(kind="item", id="seed"):
            send("reply", id=rid, result=dict(context, session_id="s", next_cursor="next",
                tracks=[dict(item="seed", title="Seed"), dict(item="one", title="One")]))
        elif method == "radio.next" and p["session_id"] == "s" and p["cursor"] == "next":
            send("reply", id=rid, result=dict(context, session_id="s", tracks=[dict(item="two", title="Two")]))
        elif method == "catalogue.detail":
            root = dict(ref=p["ref"], scope="account", subject_kind="playlist", fields=dict(title="Playlist"))
            ref = dict(service="test-music", item="recording", key="member")
            row = dict(ref=ref, scope="account", subject_kind="recording", fields=dict(title="Member"),
                       listing=dict(ref, scope="account", playable=True))
            send("reply", id=rid, result=dict(context, item=root, items=[row, row], collection_kind="finite"))
        elif method == "shutdown":
            send("reply", id=rid, result={})
            break
        else:
            send("reply", id=rid, error=dict(context, code="unavailable"))
)PY"));
        NT_COMPARE(::chmod(scriptPath.c_str(), 0700), 0);
        const std::string logPath = root->filePathString("radio.log");
        const std::string service = "test-music";
        const Json manifest{
            {"manifest_version", 1}, {"id", id}, {"name", "Radio fixture"}, {"version", "1.0.0"},
            {"executable", scriptPath}, {"args", Json::array({id, logPath})},
            {"protocol_versions", Json::array({1})},
            {"capabilities", Json::array({"connections", "catalogue", "media.resolve"})},
            {"optional_capabilities", Json::array({"radio"})},
            {"services", Json::array({service})},
            {"service_items", Json{
                {"recording", Json{{"service", service}, {"item", "recording"}, {"playable", true}}},
                {"playlist", Json{{"service", service}, {"item", "playlist"}}},
            }},
            {"destinations", Json::array({Json{{"id", "home"}, {"label", "Home"}}})},
        };
        NT_VERIFY(nt::writeFile(root->filePath("data/extensions/" + id + ".extension.json"), manifest.dump()));
        start();
        auto &core = runtime->core();
        auto *host = core.extensionHost();
        auto *player = core.player();
        NT_TRY_VERIFY(host->handleIpc("extensions-status", Json::object()).value("storage_ready", false));
        NT_VERIFY(host->setEnabled(id, true, false, {"radio"}));
        NT_VERIFY(host->handleIpc("extensions-connect", Json{{"id", id}}).value("ok", false));
        NT_TRY_VERIFY(!host->activeConnectionId(id).empty());
        Track remote;
        remote.path = MediaRef{id, "seed"}.toUri();
        remote.title = "Seed";
        remote.extensionConnectionId = host->activeConnectionId(id);
        NT_TRY_VERIFY(host->readyTrackSession(remote, "catalogue"));
        NT_TRY_VERIFY(host->readyTrackSession(remote, "radio"));
        player->resetQueue({remote, library[1]}, 0);
        NT_COMPARE(core.queueAutoplaySource(), std::string("Local Radio"));
        load();
        NT_TRY_COMPARE(player->queue().size(), std::size_t{6});
        NT_VERIFY(!nt::fileExists(logPath));
        player->resetQueue({library[1], remote}, 0);
        NT_COMPARE(core.queueAutoplaySource(), std::string("Radio fixture"));
        const auto seed = player->queue().back().queueOccurrenceId;
        const auto extLoad = load();
        NT_VERIFY(extLoad.value("loading", false));
        NT_COMPARE(extLoad.value("queue_autoplay_source", std::string()), std::string("Radio fixture"));
        NT_TRY_VERIFY(!core.dynamicQueueLoading());
        NT_COMPARE(player->queue().size(), std::size_t{2});
        NT_VERIFY(core.queueCanGenerate());
        load();
        load();
        NT_TRY_COMPARE(player->queue().size(), std::size_t{3});
        NT_COMPARE(player->queue()[1].queueOccurrenceId, seed);
        NT_COMPARE(player->queue().back().title, std::string("One"));
        NT_COMPARE(core.queueContinuationKind(), std::string("generated"));
        NT_COMPARE(core.queueAutoplaySource(), std::string("Radio fixture"));
        const auto extQueue = core.dispatchIpcCommand("queue", Json::object(), "test", 1);
        NT_COMPARE(extQueue.value("queue_autoplay_source", std::string()), std::string("Radio fixture"));
        NT_VERIFY(!extQueue["tracks"][1].value("is_generated", false));
        NT_VERIFY(extQueue["tracks"][2].value("is_generated", false));
        NT_VERIFY(!load({{"paging", true}}).value("loading", false));
        load();
        NT_TRY_COMPARE(player->queue().size(), std::size_t{4});
        NT_COMPARE(player->queue().back().title, std::string("Two"));
        NT_VERIFY(!core.queueCanGenerate());
        NT_VERIFY(!core.dynamicQueueHasMore());
        NT_COMPARE(core.queueAutoplaySource(), std::string("Radio fixture"));
        const auto logContents = nt::readFile(logPath);
        NT_VERIFY(logContents.has_value());
        NT_COMPARE(*logContents, std::string("radio.start\nradio.start\nradio.next\n"));

        const auto session = host->readyTrackSession(remote, "catalogue").value();
        player->resetQueue({remote}, 0);
        AppCore::DynamicQueueContinuation cont;
        cont.kind = "finite";
        cont.tail = player->queue().back().queueOccurrenceId;
        cont.extensionId = id;
        cont.connection = session.connection;
        cont.detailRef = ExtensionCatalogue::Reference{service, "playlist", "list"};
        cont.nextCursor = host->seedDetailContinuationCursor(core.m_dynamicQueueOwner, session, *cont.detailRef,
                                                             cont.detailKind, cont.limit, "more");
        NT_VERIFY(!cont.nextCursor.empty());
        core.m_dynamicQueueContinuation = cont;
        NT_VERIFY(!core.queueAutoplay());
        NT_COMPARE(core.queueAutoplaySource(), std::string{});
        NT_VERIFY(load({{"paging", true}}).value("loading", false));
        NT_TRY_COMPARE(player->queue().size(), std::size_t{3});
        NT_COMPARE(player->queue()[1].path, player->queue()[2].path);
        NT_VERIFY(player->queue()[1].queueOccurrenceId != player->queue()[2].queueOccurrenceId);
        NT_VERIFY(!core.m_queueSession->generatedOccurrenceIds().contains(player->queue()[2].queueOccurrenceId));

        // A finite cursor follows the collection through deliberate Queue edits.
        player->resetQueue({library[0], remote}, 0);
        player->playAt(0);
        player->setRepeatMode(RepeatMode::One);
        cont.tail = player->queue().back().queueOccurrenceId;
        cont.nextCursor = host->seedDetailContinuationCursor(core.m_dynamicQueueOwner, session, *cont.detailRef,
                                                             cont.detailKind, cont.limit, "more");
        NT_VERIFY(!cont.nextCursor.empty());
        core.m_dynamicQueueContinuation = cont;
        player->appendTracks({library[1]});
        NT_VERIFY(core.dynamicQueueHasMore());
        player->moveRows({2}, 1);
        NT_VERIFY(core.dynamicQueueHasMore());
        player->removeRows({1});
        player->appendTracks({library[2]});
        NT_VERIFY(core.dynamicQueueHasMore());
        core.maybeTopUpDynamicQueue(0);
        NT_VERIFY(!core.dynamicQueueLoading());
        player->setRepeatMode(RepeatMode::All);
        NT_TRY_COMPARE(player->queue().size(), std::size_t{5});
        NT_COMPARE(player->queue()[2].title, std::string("Member"));
        NT_COMPARE(player->queue()[3].title, std::string("Member"));
        NT_COMPARE(player->queue()[4].path, library[2].path);
        NT_VERIFY(!core.dynamicQueueHasMore());
        NT_VERIFY(!core.queueAutoplay());
        core.m_dynamicQueueContinuation = cont;
        player->resetQueue({library[3]}, 0);
        NT_VERIFY(!core.dynamicQueueHasMore());
    }

    void finiteEnqueueStaysAfterSelectionAcrossTimingAndInFlight()
    {
        const std::string id = "fixture.queue.finite.timing";
        const std::string service = "test-music";
        NT_VERIFY(root->mkpath("data/extensions"));
        const std::string gatePath = root->filePathString("gate.go");
        const std::string logPath = root->filePathString("finite-timing.log");
        const std::string mediaUri = extensionMediaUri(id);
        NT_VERIFY(!mediaUri.empty());
        const std::string scriptPath = root->filePathString("finite_timing.py");
        NT_VERIFY(nt::writeFile(scriptPath, R"PY(#!/usr/bin/python3
import json, os, sys, time
owner, log_path, gate_path, media_uri = sys.argv[1:]
def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)
def row(key, title, occ=None):
    ref = dict(service="test-music", item="recording", key=key)
    out = dict(ref=ref, scope="account", subject_kind="recording", fields=dict(title=title),
               listing=dict(ref, scope="account", playable=True))
    if occ is not None:
        out["occurrence_key"] = occ
    return out
for line in sys.stdin:
    m = json.loads(line)
    if m["type"] == "hello":
        send("hello", protocol_version=1, extension=dict(id=owner, version="1.0.0"), capabilities=m["granted"])
        send("request", id=1, method="connections.open", deadline_ms=4000, params=dict(account="fixture", name="Fixture"))
    elif m["type"] == "reply" and m["id"] == 1:
        context = {k: m["result"][k] for k in ("connection", "generation")}
        for cap in ("media.resolve", "catalogue"):
            send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif m["type"] == "request":
        method, rid, p = m["method"], m["id"], m.get("params", {})
        if method == "media.resolve":
            send("reply", id=rid, result=dict(context, handle=dict(
                url=media_uri, expires_at_ms=4102444800000, report_context={},
                format=dict(codec="flac", sample_rate_hz=44100, bit_depth=16, channels=2))))
        elif method == "catalogue.detail":
            cur = p.get("cursor", "")
            with open(log_path, "a") as out:
                print(cur, file=out)
            if cur == "gated-p2":
                deadline = time.monotonic() + 5.0
                while not os.path.exists(gate_path) and time.monotonic() < deadline:
                    time.sleep(0.01)
            root_item = dict(ref=p["ref"], scope="account", subject_kind="playlist", fields=dict(title="Finite"))
            send("reply", id=rid, result=dict(context, item=root_item, collection_kind="finite",
                 items=[row("p2-1", "P2-1", "o5"), row("p2-2", "P2-2", "o6")]))
        elif method == "shutdown":
            send("reply", id=rid, result={})
            break
        else:
            send("reply", id=rid, error=dict(context, code="unavailable"))
)PY"));
        NT_COMPARE(::chmod(scriptPath.c_str(), 0700), 0);
        const Json manifest{
            {"manifest_version", 1}, {"id", id}, {"name", "Finite fixture"}, {"version", "1.0.0"},
            {"executable", scriptPath}, {"args", Json::array({id, logPath, gatePath, mediaUri})},
            {"protocol_versions", Json::array({1})},
            {"capabilities", Json::array({"connections", "catalogue", "media.resolve"})},
            {"services", Json::array({service})},
            {"service_items", Json{
                {"recording", Json{{"service", service}, {"item", "recording"}, {"playable", true}}},
                {"playlist", Json{{"service", service}, {"item", "playlist"}}},
            }},
            {"destinations", Json::array({Json{{"id", "home"}, {"label", "Home"}}})},
        };
        NT_VERIFY(nt::writeFile(root->filePath("data/extensions/" + id + ".extension.json"), manifest.dump()));
        start();
        auto &core = runtime->core();
        auto *host = core.extensionHost();
        auto *player = core.player();
        NT_TRY_VERIFY(host->handleIpc("extensions-status", Json::object()).value("storage_ready", false));
        NT_VERIFY(host->setEnabled(id, true, false));
        NT_VERIFY(host->handleIpc("extensions-connect", Json{{"id", id}}).value("ok", false));
        NT_TRY_VERIFY(!host->activeConnectionId(id).empty());
        const auto makeExt = [&](const std::string &key, const std::string &title) {
            Track t;
            t.path = MediaRef{id, key}.toUri();
            t.title = title;
            t.extensionConnectionId = host->activeConnectionId(id);
            return t;
        };
        const std::vector<Track> page1{makeExt("p1-1", "P1-1"), makeExt("p1-2", "P1-2"),
                                       makeExt("p1-3", "P1-3"), makeExt("p1-4", "P1-4")};
        NT_TRY_VERIFY(host->readyTrackSession(page1.front(), "catalogue"));
        const auto session = host->readyTrackSession(page1.front(), "catalogue").value();
        const auto installPage1 = [&](const std::string &cursor) {
            player->resetQueue(page1, 0);
            player->playAt(0);
            AppCore::DynamicQueueContinuation cont;
            cont.kind = "finite";
            cont.extensionId = id;
            cont.connection = session.connection;
            cont.detailRef = ExtensionCatalogue::Reference{service, "playlist", "pl-timing"};
            cont.nextCursor = host->seedDetailContinuationCursor(core.m_dynamicQueueOwner, session,
                                                                 *cont.detailRef, cont.detailKind, cont.limit, cursor);
            NT_VERIFY(!cont.nextCursor.empty());
            core.installDynamicQueueContinuation(std::move(cont));
        };
        const auto queuePaths = [&] {
            std::vector<std::string> out;
            for (const auto &row : player->queue()) out.push_back(row.path);
            return out;
        };

        // 1. Enqueue X, Y before Page 2 arrives (no eager downloading while playing P1-1).
        installPage1("p2");
        NT_TRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        NT_VERIFY(!core.dynamicQueueLoading());
        NT_VERIFY(!nt::fileExists(logPath));
        core.dispatchIpcCommand("queue-append", Json{{"paths", Json::array({library[0].path})}}, "ui", 1);
        core.dispatchIpcCommand("queue-append", Json{{"paths", Json::array({library[1].path})}}, "ui", 2);
        NT_WAIT(10);
        NT_VERIFY(!core.dynamicQueueLoading());
        NT_COMPARE(player->queue().size(), std::size_t{6});
        NT_VERIFY(load({{"paging", true}}).value("loading", false));
        NT_TRY_COMPARE(player->queue().size(), std::size_t{8});
        NT_VERIFY(!core.dynamicQueueHasMore());
        const std::vector<std::string> beforeArrivalPaths = queuePaths();
        NT_COMPARE(beforeArrivalPaths, (std::vector<std::string>{
            page1[0].path, page1[1].path, page1[2].path, page1[3].path,
            MediaRef{id, "p2-1"}.toUri(), MediaRef{id, "p2-2"}.toUri(),
            library[0].path, library[1].path,
        }));
        NT_VERIFY(core.m_queueSession->generatedOccurrenceIds().empty());

        // 2. Compare against enqueueing X, Y after Page 2 has already arrived: order must match identically.
        installPage1("p2");
        NT_VERIFY(load({{"paging", true}}).value("loading", false));
        NT_TRY_COMPARE(player->queue().size(), std::size_t{6});
        core.dispatchIpcCommand("queue-append", Json{{"paths", Json::array({library[0].path})}}, "ui", 3);
        core.dispatchIpcCommand("queue-append", Json{{"paths", Json::array({library[1].path})}}, "ui", 4);
        NT_COMPARE(queuePaths(), beforeArrivalPaths);

        // 3. Enqueue X, Y while Page 2 is in flight: consumed cursor delivers directly before X, Y.
        std::error_code ec;
        std::filesystem::remove(gatePath, ec);
        installPage1("gated-p2");
        NT_VERIFY(load({{"paging", true}}).value("loading", false));
        NT_VERIFY(core.dynamicQueueLoading());
        core.dispatchIpcCommand("queue-append", Json{{"paths", Json::array({library[0].path})}}, "ui", 5);
        core.dispatchIpcCommand("queue-append", Json{{"paths", Json::array({library[1].path})}}, "ui", 6);
        NT_COMPARE(player->queue().size(), std::size_t{6});
        NT_VERIFY(nt::writeFile(gatePath, ""));
        NT_TRY_COMPARE(player->queue().size(), std::size_t{8});
        NT_TRY_VERIFY(!core.dynamicQueueLoading());
        NT_VERIFY(!core.dynamicQueueHasMore());
        NT_COMPARE(queuePaths(), beforeArrivalPaths);
        NT_VERIFY(core.m_queueSession->generatedOccurrenceIds().empty());
    }

    void finitePlayPlayNextDuplicatesEditsAndUndo()
    {
        const std::string id = "fixture.queue.finite.edits";
        const std::string service = "test-music";
        NT_VERIFY(root->mkpath("data/extensions"));
        const std::string mediaUri = extensionMediaUri(id);
        NT_VERIFY(!mediaUri.empty());
        const std::string scriptPath = root->filePathString("finite_edits.py");
        NT_VERIFY(nt::writeFile(scriptPath, R"PY(#!/usr/bin/python3
import json, sys
owner, media_uri = sys.argv[1:]
def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)
def row(key, title, occ=None):
    ref = dict(service="test-music", item="recording", key=key)
    out = dict(ref=ref, scope="account", subject_kind="recording", fields=dict(title=title),
               listing=dict(ref, scope="account", playable=True))
    if occ is not None:
        out["occurrence_key"] = occ
    return out
for line in sys.stdin:
    m = json.loads(line)
    if m["type"] == "hello":
        send("hello", protocol_version=1, extension=dict(id=owner, version="1.0.0"), capabilities=m["granted"])
        send("request", id=1, method="connections.open", deadline_ms=4000, params=dict(account="fixture", name="Fixture"))
    elif m["type"] == "reply" and m["id"] == 1:
        context = {k: m["result"][k] for k in ("connection", "generation")}
        for cap in ("media.resolve", "catalogue"):
            send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif m["type"] == "request":
        method, rid, p = m["method"], m["id"], m.get("params", {})
        if method == "media.resolve":
            send("reply", id=rid, result=dict(context, handle=dict(
                url=media_uri, expires_at_ms=4102444800000, report_context={},
                format=dict(codec="flac", sample_rate_hz=44100, bit_depth=16, channels=2))))
        elif method == "catalogue.detail":
            cur = p.get("cursor", "")
            root_item = dict(ref=p["ref"], scope="account", subject_kind="playlist", fields=dict(title="Edits"))
            if cur == "dup-p2":
                items = [row("dup", "Dup P2", "dup-2")]
            else:
                items = [row("p2-1", "P2-1", "p2-o1"), row("p2-2", "P2-2", "p2-o2")]
            send("reply", id=rid, result=dict(context, item=root_item, collection_kind="finite", items=items))
        elif method == "shutdown":
            send("reply", id=rid, result={})
            break
        else:
            send("reply", id=rid, error=dict(context, code="unavailable"))
)PY"));
        NT_COMPARE(::chmod(scriptPath.c_str(), 0700), 0);
        const Json manifest{
            {"manifest_version", 1}, {"id", id}, {"name", "Finite edits"}, {"version", "1.0.0"},
            {"executable", scriptPath}, {"args", Json::array({id, mediaUri})},
            {"protocol_versions", Json::array({1})},
            {"capabilities", Json::array({"connections", "catalogue", "media.resolve"})},
            {"services", Json::array({service})},
            {"service_items", Json{
                {"recording", Json{{"service", service}, {"item", "recording"}, {"playable", true}}},
                {"playlist", Json{{"service", service}, {"item", "playlist"}}},
            }},
            {"destinations", Json::array({Json{{"id", "home"}, {"label", "Home"}}})},
        };
        NT_VERIFY(nt::writeFile(root->filePath("data/extensions/" + id + ".extension.json"), manifest.dump()));
        start();
        auto &core = runtime->core();
        auto *host = core.extensionHost();
        auto *player = core.player();
        NT_TRY_VERIFY(host->handleIpc("extensions-status", Json::object()).value("storage_ready", false));
        NT_VERIFY(host->setEnabled(id, true, false));
        NT_VERIFY(host->handleIpc("extensions-connect", Json{{"id", id}}).value("ok", false));
        NT_TRY_VERIFY(!host->activeConnectionId(id).empty());
        const auto makeExt = [&](const std::string &key, const std::string &title) {
            Track t;
            t.path = MediaRef{id, key}.toUri();
            t.title = title;
            t.extensionConnectionId = host->activeConnectionId(id);
            return t;
        };
        const std::vector<Track> page1{makeExt("p1-1", "P1-1"), makeExt("p1-2", "P1-2"),
                                       makeExt("p1-3", "P1-3"), makeExt("p1-4", "P1-4")};
        NT_TRY_VERIFY(host->readyTrackSession(page1.front(), "catalogue"));
        const auto session = host->readyTrackSession(page1.front(), "catalogue").value();
        const auto seed = [&](const std::vector<Track> &initial, int startIdx, const std::string &cursor) {
            player->resetQueue(initial, startIdx);
            if (startIdx >= 0) player->playAt(startIdx);
            AppCore::DynamicQueueContinuation cont;
            cont.kind = "finite";
            cont.extensionId = id;
            cont.connection = session.connection;
            cont.detailRef = ExtensionCatalogue::Reference{service, "playlist", "pl-edits"};
            cont.nextCursor = host->seedDetailContinuationCursor(core.m_dynamicQueueOwner, session,
                                                                 *cont.detailRef, cont.detailKind, cont.limit, cursor);
            NT_VERIFY(!cont.nextCursor.empty());
            core.installDynamicQueueContinuation(std::move(cont));
        };

        // 1. Explicit Play starts Z immediately, does not eagerly download Page 2,
        // and keeps Z playing undisturbed when Page 2 splices before X, Z.
        seed(page1, 0, "p2");
        NT_TRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        core.submitQueueTracks({library[0]}, AppCore::QueuePlacement::Append, false, 0, "ui");
        core.submitQueueTracks({library[1]}, AppCore::QueuePlacement::Play, true, 0, "ui");
        NT_COMPARE(player->queueIndex(), 5);
        NT_COMPARE(player->currentTrack().path, library[1].path);
        NT_COMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        player->backend()->seek(15000);
        const std::string playingOcc = player->currentOccurrenceId();
        const std::string playbackSession = player->currentPlaybackSessionId();
        NT_WAIT(10);
        NT_VERIFY(!core.dynamicQueueLoading());
        NT_VERIFY(load({{"paging", true}}).value("loading", false));
        NT_TRY_COMPARE(player->queue().size(), std::size_t{8});
        NT_COMPARE(player->queueIndex(), 7);
        NT_COMPARE(player->currentOccurrenceId(), playingOcc);
        NT_COMPARE(player->currentPlaybackSessionId(), playbackSession);
        NT_COMPARE(player->backend()->position(), std::int64_t{15000});
        NT_COMPARE(player->queue()[4].title, std::string("P2-1"));
        NT_COMPARE(player->queue()[5].title, std::string("P2-2"));
        NT_COMPARE(player->queue()[6].path, library[0].path);
        NT_COMPARE(player->queue()[7].path, library[1].path);

        // 2. Play Next keeps priority right at the finite tail ahead of Page 2 and manual X, Y.
        player->setRepeatMode(RepeatMode::One); // hold automatic top-up while staging the boundary
        seed({page1[0], page1[1]}, 1, "p2"); // playing P1-2 (tail of Page 1)
        NT_TRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        core.submitQueueTracks({library[0], library[1]}, AppCore::QueuePlacement::Append, false, 0, "ui");
        core.submitQueueTracks({library[2]}, AppCore::QueuePlacement::Next, false, 0, "ui");
        NT_COMPARE(player->playNextInsertIndex(), 3);
        NT_COMPARE(player->queue()[2].path, library[2].path);
        player->setRepeatMode(RepeatMode::Off);
        NT_TRY_COMPARE(player->queue().size(), std::size_t{7});
        NT_COMPARE(player->queue()[2].path, library[2].path); // Play Next detour stays before Page 2
        NT_COMPARE(player->playNextInsertIndex(), 3);         // Page 2 is NOT absorbed into Play Next
        NT_COMPARE(player->queue()[3].title, std::string("P2-1"));
        NT_COMPARE(player->queue()[4].title, std::string("P2-2"));
        NT_COMPARE(player->queue()[5].path, library[0].path);
        NT_COMPARE(player->queue()[6].path, library[1].path);

        // 3. Identical recordings with distinct occurrences use occurrence identity for the boundary.
        const Track dup = makeExt("dup", "Dup");
        seed({page1[0], page1[1], page1[2], dup}, 0, "dup-p2");
        const std::string p1DupOcc = player->queue()[3].queueOccurrenceId;
        core.submitQueueTracks({dup}, AppCore::QueuePlacement::Append, false, 0, "ui");
        const std::string manualDupOcc = player->queue()[4].queueOccurrenceId;
        NT_VERIFY(p1DupOcc != manualDupOcc);
        NT_VERIFY(load({{"paging", true}}).value("loading", false));
        NT_TRY_COMPARE(player->queue().size(), std::size_t{6});
        NT_COMPARE(player->queue()[3].queueOccurrenceId, p1DupOcc);
        NT_COMPARE(player->queue()[4].path, dup.path);
        NT_VERIFY(player->queue()[4].queueOccurrenceId != p1DupOcc);
        NT_VERIFY(player->queue()[4].queueOccurrenceId != manualDupOcc);
        NT_COMPARE(player->queue()[5].queueOccurrenceId, manualDupOcc);
        NT_VERIFY(core.m_queueSession->generatedOccurrenceIds().empty());

        // 4. Tail remove + Undo, tail move, and Enqueue Undo/Redo across Page 2 arrival.
        seed(page1, 0, "p2");
        core.submitQueueTracks({library[0]}, AppCore::QueuePlacement::Append, false, 0, "ui");
        const std::string removedTailOcc = player->queue()[3].queueOccurrenceId;
        player->removeRows({3}, "ui");
        NT_COMPARE(player->queue().size(), std::size_t{4});
        NT_VERIFY(core.dynamicQueueHasMore());
        NT_VERIFY(load({{"paging", true}}).value("loading", false));
        NT_TRY_COMPARE(player->queue().size(), std::size_t{6});
        NT_COMPARE(player->queue()[3].title, std::string("P2-1"));
        NT_COMPARE(player->queue()[4].title, std::string("P2-2"));
        NT_COMPARE(player->queue()[5].path, library[0].path);
        // Undo restores P1-4 in its exact original slot before P2-1.
        {
            const auto undo1 = player->undoQueueEditForActor("ui");
            NT_COMPARE(undo1.status, PlayerCore::UndoStatus::Applied);
        }
        NT_COMPARE(player->queue().size(), std::size_t{7});
        NT_COMPARE(player->queue()[3].queueOccurrenceId, removedTailOcc);
        NT_COMPARE(player->queue()[4].title, std::string("P2-1"));
        NT_COMPARE(player->queue()[6].path, library[0].path);
        // Next Undo removes only manual library[0], never Page 2; Redo restores it after Page 2.
        {
            const auto undo2 = player->undoQueueEditForActor("ui");
            NT_COMPARE(undo2.status, PlayerCore::UndoStatus::Applied);
        }
        NT_COMPARE(player->queue().size(), std::size_t{6});
        NT_COMPARE(player->queue().back().title, std::string("P2-2"));
        {
            const auto redo1 = player->redoQueueEditForActor("ui");
            NT_COMPARE(redo1.status, PlayerCore::UndoStatus::Applied);
        }
        NT_COMPARE(player->queue().size(), std::size_t{7});
        NT_COMPARE(player->queue().back().path, library[0].path);

        // Moving the loaded tail earlier keeps finite paging intact and splices after the remaining finite tail.
        seed(page1, 0, "p2");
        core.submitQueueTracks({library[0]}, AppCore::QueuePlacement::Append, false, 0, "ui");
        player->moveRows({3}, 0, "ui"); // [P1-4, P1-1, P1-2, P1-3, X]
        NT_VERIFY(core.dynamicQueueHasMore());
        NT_VERIFY(load({{"paging", true}}).value("loading", false));
        NT_TRY_COMPARE(player->queue().size(), std::size_t{7});
        NT_COMPARE(player->queue()[0].title, std::string("P1-4"));
        NT_COMPARE(player->queue()[3].title, std::string("P1-3"));
        NT_COMPARE(player->queue()[4].title, std::string("P2-1"));
        NT_COMPARE(player->queue()[5].title, std::string("P2-2"));
        NT_COMPARE(player->queue()[6].path, library[0].path);
    }

    void finiteRepeatExpiredCursorRetryExhaustionAndStaleContext()
    {
        const std::string id = "fixture.queue.finite.recovery";
        const std::string service = "test-music";
        NT_VERIFY(root->mkpath("data/extensions"));
        const std::string gatePath = root->filePathString("recovery-gate.go");
        const std::string logPath = root->filePathString("finite-recovery.log");
        const std::string mediaUri = extensionMediaUri(id);
        NT_VERIFY(!mediaUri.empty());
        const std::string scriptPath = root->filePathString("finite_recovery.py");
        NT_VERIFY(nt::writeFile(scriptPath, R"PY(#!/usr/bin/python3
import json, os, sys, time
owner, log_path, gate_path, media_uri = sys.argv[1:]
failed_once = False
expired_once = False
def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)
def row(key, title, occ=None, playable=True):
    ref = dict(service="test-music", item="recording", key=key)
    out = dict(ref=ref, scope="account", subject_kind="recording", fields=dict(title=title))
    if playable:
        out["listing"] = dict(ref, scope="account", playable=True)
    if occ is not None:
        out["occurrence_key"] = occ
    return out
for line in sys.stdin:
    m = json.loads(line)
    if m["type"] == "hello":
        send("hello", protocol_version=1, extension=dict(id=owner, version="1.0.0"), capabilities=m["granted"])
        send("request", id=1, method="connections.open", deadline_ms=4000, params=dict(account="fixture", name="Fixture"))
    elif m["type"] == "reply" and m["id"] == 1:
        context = {k: m["result"][k] for k in ("connection", "generation")}
        for cap in ("media.resolve", "catalogue"):
            send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif m["type"] == "request":
        method, rid, p = m["method"], m["id"], m.get("params", {})
        if method == "media.resolve":
            send("reply", id=rid, result=dict(context, handle=dict(
                url=media_uri, expires_at_ms=4102444800000, report_context={},
                format=dict(codec="flac", sample_rate_hz=44100, bit_depth=16, channels=2))))
        elif method == "catalogue.detail":
            cur = p.get("cursor", "")
            refresh = bool(p.get("refresh", False))
            with open(log_path, "a") as out:
                print(f"{cur}|refresh={int(refresh)}", file=out)
            root_item = dict(ref=p["ref"], scope="account", subject_kind="playlist", fields=dict(title="Recovery"))
            if cur in ("buf-p2", "stale-p2"):
                deadline = time.monotonic() + 5.0
                while not os.path.exists(gate_path) and time.monotonic() < deadline:
                    time.sleep(0.01)
                send("reply", id=rid, result=dict(context, item=root_item, collection_kind="finite",
                     items=[row("p2-1", "P2-1", "o5"), row("p2-2", "P2-2", "o6")]))
            elif cur == "empty-p2":
                send("reply", id=rid, result=dict(context, item=root_item, collection_kind="finite",
                     next="after-empty-p3", items=[row("dead", "Unavailable", "u1", playable=False)]))
            elif cur == "after-empty-p3":
                send("reply", id=rid, result=dict(context, item=root_item, collection_kind="finite",
                     items=[row("p3-1", "P3-1", "o7")]))
            elif cur == "fail-once":
                if not failed_once:
                    failed_once = True
                    send("reply", id=rid, error=dict(context, code="upstream_unavailable"))
                else:
                    send("reply", id=rid, result=dict(context, item=root_item, collection_kind="finite",
                         items=[row("p2-1", "P2-1", "o5"), row("p2-2", "P2-2", "o6")]))
            elif cur == "expired-p2":
                if not expired_once:
                    expired_once = True
                    send("reply", id=rid, error=dict(context, code="stale_cursor"))
                else:
                    send("reply", id=rid, error=dict(context, code="stale_cursor"))
            elif refresh and cur == "":
                send("reply", id=rid, result=dict(context, item=root_item, collection_kind="finite",
                     next="fresh-p2",
                     items=[row("p1-1", "P1-1", "o1"), row("p1-2", "P1-2", "o2"),
                            row("p1-3", "P1-3", "o3"), row("p1-4", "P1-4", "o4")]))
            elif cur == "fresh-p2":
                send("reply", id=rid, result=dict(context, item=root_item, collection_kind="finite",
                     items=[row("p2-1", "P2-1", "o5"), row("p2-2", "P2-2", "o6")]))
            else:
                send("reply", id=rid, error=dict(context, code="unavailable"))
        elif method == "shutdown":
            send("reply", id=rid, result={})
            break
        else:
            send("reply", id=rid, error=dict(context, code="unavailable"))
)PY"));
        NT_COMPARE(::chmod(scriptPath.c_str(), 0700), 0);
        const Json manifest{
            {"manifest_version", 1}, {"id", id}, {"name", "Finite recovery"}, {"version", "1.0.0"},
            {"executable", scriptPath}, {"args", Json::array({id, logPath, gatePath, mediaUri})},
            {"protocol_versions", Json::array({1})},
            {"capabilities", Json::array({"connections", "catalogue", "media.resolve"})},
            {"services", Json::array({service})},
            {"service_items", Json{
                {"recording", Json{{"service", service}, {"item", "recording"}, {"playable", true}}},
                {"playlist", Json{{"service", service}, {"item", "playlist"}}},
            }},
            {"destinations", Json::array({Json{{"id", "home"}, {"label", "Home"}}})},
        };
        NT_VERIFY(nt::writeFile(root->filePath("data/extensions/" + id + ".extension.json"), manifest.dump()));
        start();
        auto &core = runtime->core();
        auto *host = core.extensionHost();
        auto *player = core.player();
        NT_TRY_VERIFY(host->handleIpc("extensions-status", Json::object()).value("storage_ready", false));
        NT_VERIFY(host->setEnabled(id, true, false));
        NT_VERIFY(host->handleIpc("extensions-connect", Json{{"id", id}}).value("ok", false));
        NT_TRY_VERIFY(!host->activeConnectionId(id).empty());
        const auto makeExt = [&](const std::string &key, const std::string &title) {
            Track t;
            t.path = MediaRef{id, key}.toUri();
            t.title = title;
            t.extensionConnectionId = host->activeConnectionId(id);
            return t;
        };
        const std::vector<Track> page1{makeExt("p1-1", "P1-1"), makeExt("p1-2", "P1-2"),
                                       makeExt("p1-3", "P1-3"), makeExt("p1-4", "P1-4")};
        NT_TRY_VERIFY(host->readyTrackSession(page1.front(), "catalogue"));
        const auto session = host->readyTrackSession(page1.front(), "catalogue").value();
        const auto readLog = [&] {
            const auto content = nt::readFile(logPath);
            return content ? splitNonEmptyLines(*content) : std::vector<std::string>{};
        };
        const auto seed = [&](int startIdx, const std::string &cursor, const Json &outcome = Json::object()) {
            player->resetQueue(page1, startIdx);
            if (startIdx >= 0) player->playAt(startIdx);
            AppCore::DynamicQueueContinuation cont;
            cont.kind = "finite";
            cont.extensionId = id;
            cont.connection = session.connection;
            cont.detailRef = ExtensionCatalogue::Reference{service, "playlist", "pl-recovery"};
            cont.nextCursor = host->seedDetailContinuationCursor(core.m_dynamicQueueOwner, session,
                                                                 *cont.detailRef, cont.detailKind, cont.limit, cursor,
                                                                 outcome);
            NT_VERIFY(!cont.nextCursor.empty());
            core.installDynamicQueueContinuation(std::move(cont));
        };

        // 1. Repeat One buffers an in-flight consumed finite page; Repeat All delivers it before X, Y without re-fetching.
        std::error_code ec;
        std::filesystem::remove(gatePath, ec);
        std::filesystem::remove(logPath, ec);
        seed(0, "buf-p2");
        NT_TRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        core.submitQueueTracks({library[0], library[1]}, AppCore::QueuePlacement::Append, false, 0, "ui");
        // Advancing playback to P1-3 (index 2, within 2 of finite boundary 3) triggers automatic top-up despite X, Y.
        player->playAt(2);
        NT_TRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
        NT_TRY_VERIFY(core.dynamicQueueLoading());
        player->setRepeatMode(RepeatMode::One);
        NT_VERIFY(nt::writeFile(gatePath, ""));
        NT_TRY_VERIFY(!core.dynamicQueueLoading());
        NT_COMPARE(player->queue().size(), std::size_t{6}); // buffered, not dropped
        NT_VERIFY(core.dynamicQueueHasMore());
        const auto callsAfterBuffer = readLog().size();
        NT_COMPARE(callsAfterBuffer, std::size_t{1});
        player->setRepeatMode(RepeatMode::All);
        NT_TRY_COMPARE(player->queue().size(), std::size_t{8});
        NT_COMPARE(readLog().size(), callsAfterBuffer); // delivered from buffer, no duplicate provider fetch
        NT_COMPARE(player->queue()[4].title, std::string("P2-1"));
        NT_COMPARE(player->queue()[5].title, std::string("P2-2"));
        NT_COMPARE(player->queue()[6].path, library[0].path);
        NT_COMPARE(player->queue()[7].path, library[1].path);
        player->setRepeatMode(RepeatMode::Off);

        // 2. All-unavailable page follows automatically and splices Page 3 before X, Y.
        seed(0, "empty-p2");
        core.submitQueueTracks({library[0], library[1]}, AppCore::QueuePlacement::Append, false, 0, "ui");
        NT_VERIFY(load({{"paging", true}}).value("loading", false));
        NT_TRY_COMPARE(player->queue().size(), std::size_t{7});
        NT_COMPARE(player->queue()[4].title, std::string("P3-1"));
        NT_COMPARE(player->queue()[5].path, library[0].path);
        NT_COMPARE(player->queue()[6].path, library[1].path);

        // 3. Failed continuation sets manual retry without losing X, Y or cursor; manual retry succeeds.
        seed(0, "fail-once");
        core.submitQueueTracks({library[0], library[1]}, AppCore::QueuePlacement::Append, false, 0, "ui");
        NT_VERIFY(load({{"paging", true}}).value("loading", false));
        NT_TRY_VERIFY(!core.dynamicQueueLoading());
        NT_COMPARE(player->queue().size(), std::size_t{6});
        NT_VERIFY(core.dynamicQueueHasMore());
        NT_VERIFY(core.m_dynamicQueueContinuation && core.m_dynamicQueueContinuation->retryManually);
        NT_VERIFY(load({{"paging", true}}).value("loading", false));
        NT_TRY_COMPARE(player->queue().size(), std::size_t{8});
        NT_COMPARE(player->queue()[4].title, std::string("P2-1"));
        NT_COMPARE(player->queue()[5].title, std::string("P2-2"));
        NT_COMPARE(player->queue()[6].path, library[0].path);
        NT_COMPARE(player->queue()[7].path, library[1].path);

        // 4. Expired cursor (stale_cursor) replays Page 1 prefix and delivers only unseen Page 2 before X, Y.
        const Json p1Outcome{
            {"collection_kind", "finite"},
            {"is_dynamic", false},
            {"next", "expired-p2"},
            {"items", Json::array({
                Json{{"item", "p1-1"}, {"occurrence_key", "o1"}},
                Json{{"item", "p1-2"}, {"occurrence_key", "o2"}},
                Json{{"item", "p1-3"}, {"occurrence_key", "o3"}},
                Json{{"item", "p1-4"}, {"occurrence_key", "o4"}},
            })},
        };
        seed(0, "expired-p2", p1Outcome);
        core.submitQueueTracks({library[0], library[1]}, AppCore::QueuePlacement::Append, false, 0, "ui");
        NT_VERIFY(load({{"paging", true}}).value("loading", false));
        NT_TRY_COMPARE(player->queue().size(), std::size_t{8});
        NT_VERIFY(!core.dynamicQueueHasMore());
        NT_COMPARE(player->queue()[3].title, std::string("P1-4"));
        NT_COMPARE(player->queue()[4].title, std::string("P2-1"));
        NT_COMPARE(player->queue()[5].title, std::string("P2-2"));
        NT_COMPARE(player->queue()[6].path, library[0].path);
        NT_COMPARE(player->queue()[7].path, library[1].path);

        // 5. After finite exhaustion on a mixed queue: Autoplay off adds nothing; Autoplay on generates
        // recommendations after local Y; subsequent Enqueue and explicit Play stay BEFORE recommendations.
        NT_VERIFY(!core.queueAutoplay());
        NT_VERIFY(core.m_queueSession->generatedOccurrenceIds().empty());
        core.setQueueAutoplay(true);
        player->playAt(7); // playing local Y at the tail
        NT_TRY_VERIFY(player->queue().size() > 8);
        NT_TRY_VERIFY(!core.dynamicQueueLoading());
        NT_COMPARE(core.queueGeneratedStartIndex(), 8);
        const auto unusedLibraryTrack = [&] {
            std::unordered_set<std::string> queuedPaths;
            for (const auto &row : player->queue()) queuedPaths.insert(row.path);
            for (const auto &cand : library) {
                if (!queuedPaths.contains(cand.path)) return cand;
            }
            return library.back();
        };
        const Track manualAppend = unusedLibraryTrack();
        core.submitQueueTracks({manualAppend}, AppCore::QueuePlacement::Append, false, 0, "ui");
        NT_COMPARE(player->queue()[8].path, manualAppend.path);
        NT_VERIFY(!core.m_queueSession->generatedOccurrenceIds().contains(player->queue()[8].queueOccurrenceId));
        NT_COMPARE(core.queueGeneratedStartIndex(), 9);
        const Track manualPlay = unusedLibraryTrack();
        core.submitQueueTracks({manualPlay}, AppCore::QueuePlacement::Play, true, 0, "ui");
        NT_COMPARE(player->queue()[9].path, manualPlay.path);
        NT_COMPARE(player->queueIndex(), 9);
        NT_VERIFY(!core.m_queueSession->generatedOccurrenceIds().contains(player->queue()[9].queueOccurrenceId));
        NT_COMPARE(core.queueGeneratedStartIndex(), 10);
        core.setQueueAutoplay(false);

        // 6. Stale context: replacing Queue or removing every finite occurrence drops an in-flight page safely.
        std::filesystem::remove(gatePath, ec);
        seed(0, "stale-p2");
        NT_VERIFY(load({{"paging", true}}).value("loading", false));
        NT_VERIFY(core.dynamicQueueLoading());
        core.submitQueueTracks({library[7]}, AppCore::QueuePlacement::Replace, true, 0, "ui");
        NT_VERIFY(!core.dynamicQueueHasMore());
        NT_VERIFY(nt::writeFile(gatePath, ""));
        NT_WAIT(50);
        NT_COMPARE(player->queue().size(), std::size_t{1});
        NT_COMPARE(player->queue()[0].path, library[7].path);

        // Removing all finite rows while manual X remains clears continuation without delivering stale pages.
        std::filesystem::remove(gatePath, ec);
        seed(0, "stale-p2");
        core.submitQueueTracks({library[8]}, AppCore::QueuePlacement::Append, false, 0, "ui");
        NT_VERIFY(load({{"paging", true}}).value("loading", false));
        player->removeRows({0, 1, 2, 3}, "ui");
        NT_VERIFY(!core.dynamicQueueHasMore());
        NT_VERIFY(nt::writeFile(gatePath, ""));
        NT_WAIT(50);
        NT_COMPARE(player->queue().size(), std::size_t{1});
        NT_COMPARE(player->queue()[0].path, library[8].path);
    }

    void additiveActionsPreserveGeneratedSeparatorAndExactBoundary()
    {
        start();
        auto &core = runtime->core();
        auto *player = core.player();
        auto *session = core.m_queueSession;
        NT_VERIFY(session != nullptr);

        // Single user track -> no generated boundary yet.
        player->appendAndPlay(library[0]);
        NT_COMPARE(core.queueGeneratedStartIndex(), -1);
        NT_COMPARE(core.queueAutoplayRun(), std::string{});
        NT_COMPARE(core.ipcStatus()["queue"].value("queue_generated_start_index", -99), -1);
        NT_COMPARE(core.ipcStatus()["queue"].value("queue_autoplay_run", std::string()), std::string{});
        NT_COMPARE(core.dispatchIpcCommand("queue", Json::object(), "test", 1).value("queue_generated_start_index", -99), -1);
        NT_COMPARE(core.dispatchIpcCommand("queue", Json::object(), "test", 1).value("queue_autoplay_run", std::string()), std::string{});

        // Load generated autoplay picks -> boundary at index 1 and run_... TypeID minted.
        const auto loadStart = load();
        NT_VERIFY(loadStart.value("loading", false));
        NT_TRY_VERIFY(!core.dynamicQueueLoading());
        NT_COMPARE(player->queue().size(), std::size_t{5});
        NT_COMPARE(session->generatedOccurrenceIds().size(), std::size_t{4});
        NT_COMPARE(core.queueGeneratedStartIndex(), 1);
        const std::string runId = core.queueAutoplayRun();
        NT_VERIFY2(!runId.empty(), "Expected opaque run_... TypeID after Autoplay generation");
        {
            const auto parsed = muzaiten::musicdata::TypeId::parse(runId);
            NT_COMPARE(parsed.prefix, std::string("run"));
        }
        NT_COMPARE(core.ipcStatus()["queue"].value("queue_generated_start_index", -99), 1);
        NT_COMPARE(core.ipcStatus()["queue"].value("queue_autoplay_run", std::string()), runId);
        NT_COMPARE(core.ipcStatus().value("queue_autoplay_run", std::string()), runId);
        NT_COMPARE(core.dispatchIpcCommand("queue", Json::object(), "test", 1).value("queue_generated_start_index", -99), 1);
        NT_COMPARE(core.dispatchIpcCommand("queue", Json::object(), "test", 1).value("queue_autoplay_run", std::string()), runId);
        NT_COMPARE(core.dispatchIpcCommand("queue-slice", Json{{"offset", 0}, {"limit", 2}}, "test", 1)
                     .value("queue_generated_start_index", -99), 1);
        NT_COMPARE(core.dispatchIpcCommand("queue-slice", Json{{"offset", 0}, {"limit", 2}}, "test", 1)
                     .value("queue_autoplay_run", std::string()), runId);

        // markQueueAsSpontaneous() on an existing spontaneous queue must NOT mint a new UUID or wipe generated IDs.
        const std::string originalQueueId = session->queueId();
        NT_VERIFY(!originalQueueId.empty());
        session->markQueueAsSpontaneous();
        NT_COMPARE(session->queueId(), originalQueueId);
        NT_COMPARE(session->generatedOccurrenceIds().size(), std::size_t{4});
        NT_COMPARE(core.queueGeneratedStartIndex(), 1);
        NT_COMPARE(core.queueAutoplayRun(), runId);

        // Transitioning from "album" to "queue" via Play Next preserves generated IDs and shifts boundary to 2.
        session->setQueueIdentity("album:test", "album", 0, "Album 0", {}, /*preserveGenerated=*/true);
        NT_COMPARE(session->sourceKind(), std::string("album"));
        NT_COMPARE(session->generatedOccurrenceIds().size(), std::size_t{4});
        player->playTracksNext({library[10]});
        NT_COMPARE(session->sourceKind(), std::string("queue"));
        NT_COMPARE(session->generatedOccurrenceIds().size(), std::size_t{4});
        NT_COMPARE(player->queue().size(), std::size_t{6});
        NT_COMPARE(core.queueGeneratedStartIndex(), 2);
        NT_COMPARE(core.queueAutoplayRun(), runId);

        // Enqueuing another intended track inserts before the generated tail and shifts boundary to 3.
        core.submitQueueTracks({library[11]}, AppCore::QueuePlacement::Append);
        NT_COMPARE(player->queue().size(), std::size_t{7});
        NT_COMPARE(session->generatedOccurrenceIds().size(), std::size_t{4});
        NT_COMPARE(core.queueGeneratedStartIndex(), 3);
        NT_COMPARE(core.ipcStatus()["queue"].value("queue_generated_start_index", -99), 3);
        NT_COMPARE(core.ipcStatus()["queue"].value("queue_autoplay_run", std::string()), runId);

        // Replacing the queue DOES clear generated IDs and resets boundary and autoplay run.
        core.submitQueueTracks({library[12]}, AppCore::QueuePlacement::Replace);
        NT_COMPARE(player->queue().size(), std::size_t{1});
        NT_VERIFY(session->generatedOccurrenceIds().empty());
        NT_COMPARE(core.queueGeneratedStartIndex(), -1);
        NT_COMPARE(core.queueAutoplayRun(), std::string{});
        NT_COMPARE(core.ipcStatus()["queue"].value("queue_generated_start_index", -99), -1);
        NT_COMPARE(core.ipcStatus()["queue"].value("queue_autoplay_run", std::string()), std::string{});
    }

    void corruptPersistedAutoplayRunIsIgnored()
    {
        start();
        auto &core = runtime->core();
        auto *player = core.player();
        auto *session = core.m_queueSession;
        NT_VERIFY(session != nullptr);

        player->appendAndPlay(library[0]);
        const auto loadStart = load();
        NT_VERIFY(loadStart.value("loading", false));
        NT_TRY_VERIFY(!core.dynamicQueueLoading());
        NT_VERIFY(player->queue().size() >= 2);
        const std::string liveOcc = player->queue().back().queueOccurrenceId;
        NT_VERIFY(!liveOcc.empty());

        const Json ids = Json::array({liveOcc});
        // Non-TypeID string is discarded.
        session->restoreEphemeralIds(ids, ids, "not-a-typeid", "autoplay");
        NT_COMPARE(session->autoplayRun(), std::string{});
        NT_COMPARE(core.queueAutoplayRun(), std::string{});

        // Valid TypeID with wrong prefix (not "run") is discarded.
        session->restoreEphemeralIds(ids, ids, "playlist_00000000000000000000000001", "autoplay");
        NT_COMPARE(session->autoplayRun(), std::string{});
        NT_COMPARE(core.queueAutoplayRun(), std::string{});

        // Valid canonical run_... TypeID is accepted.
        const std::string validRun = muzaiten::musicdata::TypeId::mint("run").format();
        session->restoreEphemeralIds(ids, ids, validRun, "autoplay");
        NT_COMPARE(session->autoplayRun(), validRun);
        NT_COMPARE(core.queueAutoplayRun(), validRun);
    }

    void manifestRecommendationLabelValidation()
    {
        const std::string helperPath = root->filePathString("helper.sh");
        NT_VERIFY(nt::writeFile(helperPath, "#!/bin/sh\nexit 0\n"));
        NT_COMPARE(::chmod(helperPath.c_str(), 0700), 0);

        auto readManifest = [&](const std::string &name, const Json &extra) {
            Json obj{
                {"manifest_version", 1},
                {"id", name},
                {"name", "Label Fixture"},
                {"version", "1.0.0"},
                {"executable", helperPath},
                {"protocol_versions", Json::array({1})},
                {"capabilities", Json::array({"media.resolve"})},
                {"optional_capabilities", Json::array({"radio"})},
            };
            if (extra.is_object()) {
                for (auto it = extra.begin(); it != extra.end(); ++it) {
                    obj[it.key()] = it.value();
                }
            }
            const std::string path = root->filePathString(name + ".extension.json");
            if (!nt::writeFile(path, obj.dump())) {
                throw std::runtime_error("Cannot prepare test extension manifest");
            }
            return ExtensionManifestReader::read(path, {});
        };

        const auto omitted = readManifest("label.omitted", Json::object());
        NT_VERIFY(omitted.valid);
        NT_COMPARE(omitted.status.recommendationLabel, std::string{});
        NT_COMPARE(extensionStatusJson(omitted.status).value("recommendation_label", std::string()), std::string{});

        const auto bounded = readManifest("label.valid", Json{{"recommendation_label", "  Similar tracks  "}});
        NT_VERIFY(bounded.valid);
        NT_COMPARE(bounded.status.recommendationLabel, std::string("Similar tracks"));
        NT_COMPARE(extensionStatusJson(bounded.status).value("recommendation_label", std::string()), std::string("Similar tracks"));

        std::string utf8TooLong;
        for (int i = 0; i < 28; ++i) utf8TooLong += "\xE3\x81\x82";

        NT_VERIFY(!readManifest("label.nonstring", Json{{"recommendation_label", 42}}).valid);
        NT_VERIFY(!readManifest("label.empty", Json{{"recommendation_label", "   "}}).valid);
        NT_VERIFY(!readManifest("label.toolong", Json{{"recommendation_label", std::string(49, 'a')}}).valid);
        NT_VERIFY(!readManifest("label.utf8bytes", Json{{"recommendation_label", utf8TooLong}}).valid);
        NT_VERIFY(!readManifest("label.newline", Json{{"recommendation_label", "Similar\ntracks"}}).valid);
        NT_VERIFY(!readManifest("label.bidi", Json{{"recommendation_label", "Similar \xE2\x80\xAEtracks"}}).valid);
    }

    void multiSourceMixedQueuePreferenceAndLabels()
    {
        NT_VERIFY(root->mkpath("data/extensions"));
        const std::string scriptPath = root->filePathString("multi_radio.py");
        NT_VERIFY(nt::writeFile(scriptPath, R"PY(#!/usr/bin/python3
import json, sys, time
owner, log, tag, delay_ms = sys.argv[1:]
delay = int(delay_ms) / 1000.0
def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)
for line in sys.stdin:
    m = json.loads(line)
    if m["type"] == "hello":
        send("hello", protocol_version=1, extension=dict(id=owner, version="1.0.0"), capabilities=m["granted"])
        send("request", id=1, method="connections.open", deadline_ms=4000, params=dict(account=tag, name=tag))
    elif m["type"] == "reply" and m["id"] == 1:
        context = {k: m["result"][k] for k in ("connection", "generation")}
        for cap in ("media.resolve", "catalogue", "radio"):
            send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif m["type"] == "request":
        method, rid, p = m["method"], m["id"], m.get("params", {})
        if method.startswith("radio."):
            with open(log, "a") as out:
                print(json.dumps(dict(method=method, seed=p.get("seed"), session_id=p.get("session_id"), cursor=p.get("cursor"))), file=out)
            if delay > 0:
                time.sleep(delay)
        if method == "radio.start":
            sid = p["seed"]["id"]
            send("reply", id=rid, result=dict(context, session_id=f"{tag}-{sid}", next_cursor=f"cur-{tag}",
                tracks=[dict(item=f"{tag}-rec-1", title=f"{tag} Rec 1 from {sid}")]))
        elif method == "radio.next":
            send("reply", id=rid, result=dict(context, session_id=p["session_id"],
                tracks=[dict(item=f"{tag}-rec-2", title=f"{tag} Rec 2")]))
        elif method == "catalogue.detail":
            root_item = dict(ref=p["ref"], scope="account", subject_kind="playlist", fields=dict(title="Finite"))
            ref = dict(service=f"svc-{tag}", item="recording", key=f"{tag}-member")
            row = dict(ref=ref, scope="account", subject_kind="recording", fields=dict(title=f"{tag} Member"),
                       listing=dict(ref, scope="account", playable=True))
            send("reply", id=rid, result=dict(context, item=root_item, items=[row], collection_kind="finite"))
        elif method == "shutdown":
            send("reply", id=rid, result={})
            break
        else:
            send("reply", id=rid, error=dict(context, code="unavailable"))
)PY"));
        NT_COMPARE(::chmod(scriptPath.c_str(), 0700), 0);

        const std::string idAlpha = "fixture.ext.alpha";
        const std::string idBeta = "fixture.ext.beta";
        const std::string logAlphaPath = root->filePathString("alpha.log");
        const std::string logBetaPath = root->filePathString("beta.log");

        auto writeExt = [&](const std::string &extId, const std::string &displayName, const std::string &tag,
                            const std::string &logPath, const std::string &recLabel, int delayMs) {
            const std::string service = "svc-" + tag;
            Json manifest{
                {"manifest_version", 1}, {"id", extId}, {"name", displayName}, {"version", "1.0.0"},
                {"executable", scriptPath},
                {"args", Json::array({extId, logPath, tag, std::to_string(delayMs)})},
                {"protocol_versions", Json::array({1})},
                {"capabilities", Json::array({"connections", "catalogue", "media.resolve"})},
                {"optional_capabilities", Json::array({"radio"})},
                {"services", Json::array({service})},
                {"service_items", Json{
                    {"recording", Json{{"service", service}, {"item", "recording"}, {"playable", true}}},
                    {"playlist", Json{{"service", service}, {"item", "playlist"}}},
                }},
                {"destinations", Json::array({Json{{"id", "home"}, {"label", "Home"}}})},
            };
            if (!recLabel.empty()) manifest["recommendation_label"] = recLabel;
            NT_VERIFY(nt::writeFile(root->filePath("data/extensions/" + extId + ".extension.json"), manifest.dump()));
        };

        writeExt(idAlpha, "Alpha Stream", "alpha", logAlphaPath, "Similar tracks", 0);
        writeExt(idBeta, "Beta Wave", "beta", logBetaPath, {}, 250);

        start();
        auto &core = runtime->core();
        auto *host = core.extensionHost();
        auto *player = core.player();
        auto setSource = [&](const std::string &src) {
            return core.m_runtimeIpcV2->dispatch(
                "queue-set-autoplay-source", Json{{"source", src}}, "test", 1).value();
        };
        auto readLogLines = [](const std::string &path) {
            const auto content = nt::readFile(path);
            return content ? splitNonEmptyLines(*content) : std::vector<std::string>{};
        };

        NT_TRY_VERIFY(host->handleIpc("extensions-status", Json::object()).value("storage_ready", false));
        NT_VERIFY(host->setEnabled(idAlpha, true, false, {"radio"}));
        NT_VERIFY(host->setEnabled(idBeta, true, false, {"radio"}));
        NT_VERIFY(host->handleIpc("extensions-connect", Json{{"id", idAlpha}}).value("ok", false));
        NT_VERIFY(host->handleIpc("extensions-connect", Json{{"id", idBeta}}).value("ok", false));
        NT_TRY_VERIFY(!host->activeConnectionId(idAlpha).empty());
        NT_TRY_VERIFY(!host->activeConnectionId(idBeta).empty());

        Track alpha1, alpha2, beta1;
        alpha1.path = MediaRef{idAlpha, "seed-a1"}.toUri();
        alpha1.title = "Alpha One";
        alpha1.extensionConnectionId = host->activeConnectionId(idAlpha);
        alpha2.path = MediaRef{idAlpha, "seed-a2"}.toUri();
        alpha2.title = "Alpha Two";
        alpha2.extensionConnectionId = host->activeConnectionId(idAlpha);
        beta1.path = MediaRef{idBeta, "seed-b1"}.toUri();
        beta1.title = "Beta One";
        beta1.extensionConnectionId = host->activeConnectionId(idBeta);
        NT_TRY_VERIFY(host->readyTrackSession(alpha1, "radio"));
        NT_TRY_VERIFY(host->readyTrackSession(beta1, "radio"));

        // 1. Default Automatic picks last eligible explicit origin and exposes bounded recommendation_label.
        NT_COMPARE(core.queueAutoplayPreference(), std::string("auto"));
        player->resetQueue({alpha1, beta1, library[1]}, 0);
        NT_COMPARE(core.queueAutoplaySource(), std::string("Local Radio"));
        NT_COMPARE(core.queueAutoplayLabel(), std::string{});
        player->resetQueue({library[1], beta1, alpha1}, 0);
        NT_COMPARE(core.queueAutoplaySource(), std::string("Alpha Stream"));
        NT_COMPARE(core.queueAutoplayLabel(), std::string("Similar tracks"));
        const auto sources = core.queueAutoplaySourcesJson();
        NT_COMPARE(sources.size(), std::size_t{4});
        NT_COMPARE(sources[0].value("id", std::string()), std::string("auto"));
        NT_COMPARE(sources[1].value("id", std::string()), std::string("local"));
        NT_COMPARE(sources[2].value("id", std::string()), std::string("extension:fixture.ext.alpha"));
        NT_COMPARE(sources[2].value("recommendation_label", std::string()), std::string("Similar tracks"));
        NT_COMPARE(sources[3].value("id", std::string()), std::string("extension:fixture.ext.beta"));
        NT_COMPARE(sources[3].value("recommendation_label", std::string()), std::string{});

        // 2. Reject invalid source preferences without mutating stored preference.
        NT_COMPARE(setSource("bogus").value("code", std::string()), std::string("invalid-request"));
        NT_COMPARE(setSource("extension:INVALID!").value("code", std::string()), std::string("invalid-request"));
        NT_COMPARE(core.queueAutoplayPreference(), std::string("auto"));

        // 3. Explicit Local Radio preference on mixed queue ending in service tracks uses latest explicit local seed.
        player->resetQueue({library[2], alpha1, beta1}, 0);
        const auto pinLocal = setSource("local");
        NT_COMPARE(pinLocal.value("source", std::string()), std::string("local"));
        NT_COMPARE(core.queueAutoplayPreference(), std::string("local"));
        NT_COMPARE(core.m_state->setting("queue.autoplay.source"), std::string("local"));
        NT_COMPARE(core.queueAutoplaySource(), std::string("Local Radio"));
        NT_COMPARE(core.queueAutoplayLabel(), std::string{});
        NT_VERIFY(load().value("loading", false));
        NT_TRY_VERIFY(!core.dynamicQueueLoading());
        NT_COMPARE(player->queue().size(), std::size_t{7});
        NT_VERIFY(readLogLines(logAlphaPath).empty());
        NT_VERIFY(readLogLines(logBetaPath).empty());
        for (std::size_t i = 3; i < player->queue().size(); ++i) {
            const auto &row = player->queue()[i];
            NT_VERIFY(!row.hasServiceSource());
            NT_VERIFY(core.m_queueSession->generatedOccurrenceIds().contains(row.queueOccurrenceId));
        }

        // 4. Explicit provider preference finds that provider's own latest playable explicit seed in mixed queue.
        player->resetQueue({alpha1, library[2], alpha2, beta1, library[3]}, 0);
        const auto pinAlpha = setSource("extension:fixture.ext.alpha");
        NT_COMPARE(pinAlpha.value("source", std::string()), std::string("extension:fixture.ext.alpha"));
        NT_COMPARE(core.queueAutoplaySource(), std::string("Alpha Stream"));
        NT_COMPARE(core.queueAutoplayLabel(), std::string("Similar tracks"));
        NT_VERIFY(load().value("loading", false));
        NT_TRY_VERIFY(!core.dynamicQueueLoading());
        NT_COMPARE(player->queue().size(), std::size_t{6});
        NT_COMPARE(player->queue().back().title, std::string("alpha Rec 1 from seed-a2"));
        NT_VERIFY(core.m_queueSession->generatedOccurrenceIds().contains(player->queue().back().queueOccurrenceId));
        const auto alphaLog = readLogLines(logAlphaPath);
        NT_COMPARE(alphaLog.size(), std::size_t{1});
        {
            const auto parsed = muzaiten::native::parseJsonObject(alphaLog.front()).value_or(Json::object());
            NT_COMPARE(parsed["seed"].value("id", std::string()), std::string("seed-a2"));
        }
        NT_VERIFY(readLogLines(logBetaPath).empty());

        // 5. Reselecting another provider mid-session drops previous Autoplay continuation and uses new provider's seed.
        NT_VERIFY(core.m_serviceRadio.has_value());
        const auto pinBeta = setSource("extension:fixture.ext.beta");
        NT_COMPARE(pinBeta.value("source", std::string()), std::string("extension:fixture.ext.beta"));
        NT_VERIFY(!core.m_serviceRadio.has_value());
        NT_COMPARE(core.queueAutoplaySource(), std::string("Beta Wave"));
        NT_COMPARE(core.queueAutoplayLabel(), std::string{});
        NT_VERIFY(load().value("loading", false));
        NT_TRY_VERIFY(!core.dynamicQueueLoading());
        NT_COMPARE(player->queue().size(), std::size_t{7});
        NT_COMPARE(player->queue().back().title, std::string("beta Rec 1 from seed-b1"));
        NT_COMPARE(readLogLines(logAlphaPath).size(), std::size_t{1});
        NT_COMPARE(readLogLines(logBetaPath).size(), std::size_t{1});

        // 6. Stale reply rejection when switching preference while a recommendation request is in flight.
        player->resetQueue({library[3], beta1, alpha2}, 0);
        NT_COMPARE(setSource("extension:fixture.ext.beta").value("source", std::string()), std::string("extension:fixture.ext.beta"));
        const std::size_t beforeStale = player->queue().size();
        NT_VERIFY(load().value("loading", false));
        NT_COMPARE(setSource("extension:fixture.ext.alpha").value("source", std::string()), std::string("extension:fixture.ext.alpha"));
        NT_TRY_VERIFY(!core.dynamicQueueLoading());
        NT_COMPARE(player->queue().size(), beforeStale);

        // 7. Account/binding isolation + missing/ineligible skip with visible reason + return to Automatic.
        Track alphaWrongAccount = alpha1;
        alphaWrongAccount.extensionConnectionId = "0000000000000000000000000000dead";
        Track alphaMissing = alpha2;
        alphaMissing.missing = true;
        player->resetQueue({alphaWrongAccount, alphaMissing, library[3]}, 0);
        NT_COMPARE(setSource("extension:fixture.ext.alpha").value("source", std::string()), std::string("extension:fixture.ext.alpha"));
        NT_VERIFY(!core.queueCanGenerate());
        NT_VERIFY(core.queueAutoplayReason().contains("another account"));
        NT_VERIFY(!load().value("loading", false));
        NT_COMPARE(readLogLines(logAlphaPath).size(), std::size_t{1});

        player->resetQueue({library[3]}, 0);
        NT_VERIFY(!core.queueCanGenerate());
        NT_COMPARE(core.queueAutoplayReason(), std::string("No Alpha Stream track in the queue"));

        NT_VERIFY(host->setEnabled(idAlpha, false, false, {}));
        NT_VERIFY(!core.queueCanGenerate());
        NT_COMPARE(core.queueAutoplayReason(), std::string("Alpha Stream is disabled"));
        // Switching back to Automatic restores local Autoplay immediately.
        NT_COMPARE(setSource("auto").value("source", std::string()), std::string("auto"));
        NT_VERIFY(core.queueCanGenerate());
        NT_COMPARE(core.queueAutoplaySource(), std::string("Local Radio"));
        NT_COMPARE(core.queueAutoplayReason(), std::string{});

        // 8. Explicit Start Radio stays explicit and finite pages run before Autoplay even with local preference pinned.
        NT_VERIFY(host->setEnabled(idAlpha, true, false, {"radio"}));
        NT_VERIFY(host->handleIpc("extensions-connect", Json{{"id", idAlpha}}).value("ok", false));
        NT_TRY_VERIFY(!host->activeConnectionId(idAlpha).empty());
        alpha2.extensionConnectionId = host->activeConnectionId(idAlpha);
        NT_TRY_VERIFY(host->readyTrackSession(alpha2, "radio"));
        NT_COMPARE(setSource("local").value("source", std::string()), std::string("local"));
        const auto alphaSession = host->readyTrackSession(alpha2, "radio").value();
        ExtensionRadioPage startPage;
        startPage.sessionId = "explicit-radio";
        startPage.nextCursor = "cur-exp";
        startPage.accountPin = alphaSession.connection.id;
        Track expTrack = alpha2;
        expTrack.path = MediaRef{idAlpha, "exp-1"}.toUri();
        expTrack.title = "Explicit Radio 1";
        startPage.tracks = {alpha2, expTrack};
        const auto started = core.startServiceRadioQueue(alphaSession, alpha2, startPage, "test");
        NT_VERIFY(!started.contains("error"));
        NT_COMPARE(core.queueAutoplaySource(), std::string("Alpha Stream"));
        NT_COMPARE(core.queueAutoplayLabel(), std::string("Similar tracks"));
        NT_VERIFY(core.queueCanGenerate());

        // Finite continuation takes precedence over Autoplay generation.
        const auto catSession = host->readyTrackSession(alpha2, "catalogue").value();
        player->resetQueue({library[3], alpha2}, 0);
        AppCore::DynamicQueueContinuation finiteCont;
        finiteCont.kind = "finite";
        finiteCont.tail = player->queue().back().queueOccurrenceId;
        finiteCont.extensionId = idAlpha;
        finiteCont.connection = catSession.connection;
        finiteCont.detailRef = ExtensionCatalogue::Reference{"svc-alpha", "playlist", "list"};
        finiteCont.nextCursor = host->seedDetailContinuationCursor(
            core.m_dynamicQueueOwner, catSession, *finiteCont.detailRef,
            finiteCont.detailKind, finiteCont.limit, "p2");
        NT_VERIFY(!finiteCont.nextCursor.empty());
        core.m_dynamicQueueContinuation = finiteCont;
        NT_COMPARE(core.queueContinuationKind(), std::string("finite"));
        NT_VERIFY(!core.queueCanGenerate());
        NT_VERIFY(load({{"paging", true}}).value("loading", false));
        NT_TRY_COMPARE(player->queue().size(), std::size_t{3});
        NT_COMPARE(player->queue().back().title, std::string("alpha Member"));
        NT_VERIFY(!core.m_queueSession->generatedOccurrenceIds().contains(player->queue().back().queueOccurrenceId));
        // Once finite pages finish, pinned Local Radio becomes eligible again.
        NT_VERIFY(core.queueCanGenerate());
        NT_COMPARE(core.queueAutoplaySource(), std::string("Local Radio"));
        {
            const auto exported = core.m_runtimeIpcV2->dispatch("ui-legacy-settings-export", Json::object(), "test", 1).value();
            NT_COMPARE(exported["settings"].value("queue.autoplay.source", std::string()), std::string("local"));
        }
    }

    void perOccurrenceGeneratedProvenanceSurvivesRestartAndRejectsMalformedOrManual()
    {
        start();
        std::string manual0Occ, radio1Occ, radio2Occ, manual1Occ, detourOcc, auto1Occ, auto2Occ, manual2Occ, deadOcc;
        std::string run1, run2;
        std::string persistedQueueId;
        {
            auto &core = runtime->core();
            auto *player = core.player();
            auto *session = core.m_queueSession;
            NT_VERIFY(session != nullptr);

            // 1. Manual seed track.
            player->appendAndPlay(library[0]);
            manual0Occ = player->queue().at(0).queueOccurrenceId;
            NT_VERIFY(!manual0Occ.empty());

            // 2. First generated run (via = "radio").
            session->beginGeneratedBatch("radio", /*newRun=*/true);
            player->injectTracks({library[1], library[2]});
            NT_COMPARE(player->queue().size(), std::size_t{3});
            radio1Occ = player->queue().at(1).queueOccurrenceId;
            radio2Occ = player->queue().at(2).queueOccurrenceId;
            run1 = session->autoplayRun();
            NT_VERIFY(QueueSession::isValidEntryRunId(run1));

            // 3. Manual neighbor + explicit non-generated manual detour between runs.
            player->appendTracks({library[3]});
            manual1Occ = player->queue().at(3).queueOccurrenceId;
            const std::vector<std::string> detourIds = session->enqueueEphemeral({library[4]}, /*playNext=*/false, "test");
            NT_COMPARE(detourIds.size(), std::size_t{1});
            detourOcc = detourIds.at(0);

            // 4. Second generated run (via = "autoplay", distinct run ID).
            session->beginGeneratedBatch("autoplay", /*newRun=*/true);
            player->injectTracks({library[5], library[6]});
            auto1Occ = player->queue().at(5).queueOccurrenceId;
            auto2Occ = player->queue().at(6).queueOccurrenceId;
            run2 = session->autoplayRun();
            NT_VERIFY(QueueSession::isValidEntryRunId(run2));
            NT_VERIFY(run2 != run1);

            // 5. Trailing manual neighbor + a generated track that is removed before save.
            player->appendTracks({library[7]});
            manual2Occ = player->queue().at(7).queueOccurrenceId;
            player->injectTracks({library[8]});
            deadOcc = player->queue().at(8).queueOccurrenceId;
            NT_VERIFY(session->generatedOccurrenceIds().contains(deadOcc));
            player->removeRows({8});
            NT_COMPARE(player->queue().size(), std::size_t{8});

            // Persist queue state and verify live-only per-occurrence provenance in both queue.state and queue.ephemeral.
            session->saveQueueState();
            session->saveCoreEphemeralIds();
            NT_VERIFY(nt::RuntimeFixture::flushSettings(*core.settings()));
            persistedQueueId = session->queueId();

            const auto persistedEphemeral = muzaiten::native::parseJsonObject(
                core.settings()->setting("queue.ephemeral")).value_or(Json::object());
            NT_COMPARE(persistedEphemeral.value("key", std::string()), persistedQueueId);
            const auto &persistedProv = persistedEphemeral["generated_provenance"];
            NT_COMPARE(persistedProv.size(), std::size_t{4});
            NT_VERIFY(!persistedProv.contains(manual0Occ));
            NT_VERIFY(!persistedProv.contains(manual1Occ));
            NT_VERIFY(!persistedProv.contains(detourOcc));
            NT_VERIFY(!persistedProv.contains(manual2Occ));
            NT_VERIFY(!persistedProv.contains(deadOcc));
            NT_COMPARE(persistedProv[radio1Occ].value("via", std::string()), std::string("radio"));
            NT_COMPARE(persistedProv[radio1Occ].value("run", std::string()), run1);
            NT_COMPARE(persistedProv[radio2Occ].value("via", std::string()), std::string("radio"));
            NT_COMPARE(persistedProv[radio2Occ].value("run", std::string()), run1);
            NT_COMPARE(persistedProv[auto1Occ].value("via", std::string()), std::string("autoplay"));
            NT_COMPARE(persistedProv[auto1Occ].value("run", std::string()), run2);
            NT_COMPARE(persistedProv[auto2Occ].value("via", std::string()), std::string("autoplay"));
            NT_COMPARE(persistedProv[auto2Occ].value("run", std::string()), run2);
            NT_COMPARE(persistedEphemeral.value("autoplay_run", std::string()), run2);
            NT_COMPARE(persistedEphemeral.value("autoplay_via", std::string()), std::string("autoplay"));
        }

        // Full restart against the same isolated state root.
        NT_VERIFY(runtime->shutdown());
        runtime.reset();
        runtime = std::make_unique<nt::RuntimeFixture>();
        NT_VERIFY2(runtime->start(), runtime->startupError().c_str());

        auto &core = runtime->core();
        auto *player = core.player();
        auto *session = core.m_queueSession;
        NT_VERIFY(session != nullptr);
        NT_COMPARE(session->queueId(), persistedQueueId);
        NT_COMPARE(player->queue().size(), std::size_t{8});
        NT_COMPARE(session->generatedOccurrenceIds().size(), std::size_t{4});
        NT_VERIFY(!session->generatedOccurrenceIds().contains(manual0Occ));
        NT_VERIFY(!session->generatedOccurrenceIds().contains(manual1Occ));
        NT_VERIFY(!session->generatedOccurrenceIds().contains(detourOcc));
        NT_VERIFY(!session->generatedOccurrenceIds().contains(manual2Occ));
        NT_VERIFY(!session->generatedOccurrenceIds().contains(deadOcc));
        NT_COMPARE(session->autoplayRun(), run2);
        NT_COMPARE(core.queueAutoplayRun(), run2);

        const auto trackByOcc = [&](const std::string &occ) -> Track {
            for (const Track &t : player->queue()) {
                if (t.queueOccurrenceId == occ) return t;
            }
            return {};
        };

        // Verify per-occurrence playlist (act:listener) and queue (act:generated) provenance across restart.
        for (const std::string &manualOcc : {manual0Occ, manual1Occ, detourOcc, manual2Occ}) {
            const Track t = trackByOcc(manualOcc);
            NT_VERIFY(!t.queueOccurrenceId.empty());
            const auto plProv = session->entryProvenanceForTrack(t);
            NT_VERIFY(plProv.has_value());
            NT_COMPARE(plProv->act, std::string("listener"));
            NT_VERIFY(!plProv->via.has_value());
            NT_VERIFY(!plProv->run.has_value());
            NT_VERIFY(!session->queueEntryProvenanceForTrack(t).has_value());
        }
        for (const std::string &rOcc : {radio1Occ, radio2Occ}) {
            const Track t = trackByOcc(rOcc);
            const auto plProv = session->entryProvenanceForTrack(t);
            NT_VERIFY(plProv.has_value());
            NT_COMPARE(plProv->act, std::string("listener"));
            NT_VERIFY(plProv->via.has_value() && *plProv->via == "radio");
            NT_VERIFY(plProv->run.has_value() && *plProv->run == run1);
            const auto qProv = session->queueEntryProvenanceForTrack(t);
            NT_VERIFY(qProv.has_value());
            NT_COMPARE(qProv->act, std::string("generated"));
            NT_VERIFY(qProv->via.has_value() && *qProv->via == "radio");
            NT_VERIFY(qProv->run.has_value() && *qProv->run == run1);
        }
        for (const std::string &aOcc : {auto1Occ, auto2Occ}) {
            const Track t = trackByOcc(aOcc);
            const auto plProv = session->entryProvenanceForTrack(t);
            NT_VERIFY(plProv.has_value());
            NT_COMPARE(plProv->act, std::string("listener"));
            NT_VERIFY(plProv->via.has_value() && *plProv->via == "autoplay");
            NT_VERIFY(plProv->run.has_value() && *plProv->run == run2);
            const auto qProv = session->queueEntryProvenanceForTrack(t);
            NT_VERIFY(qProv.has_value());
            NT_COMPARE(qProv->act, std::string("generated"));
            NT_VERIFY(qProv->via.has_value() && *qProv->via == "autoplay");
            NT_VERIFY(qProv->run.has_value() && *qProv->run == run2);
        }

        // Verify legacy settings restore (no generated_provenance key): valid via, empty via default, and corrupt via.
        const Json allEphemeral = Json::array({radio1Occ, radio2Occ, detourOcc, auto1Occ, auto2Occ, deadOcc});
        const Json allGenerated = Json::array({radio1Occ, radio2Occ, auto1Occ, auto2Occ, deadOcc});
        const std::string legacyRun = muzaiten::musicdata::TypeId::mint("run").format();

        session->restoreEphemeralIds(allEphemeral, allGenerated, legacyRun, "radio");
        NT_COMPARE(session->autoplayRun(), legacyRun);
        NT_COMPARE(session->generatedOccurrenceIds().size(), std::size_t{4});
        NT_VERIFY(!session->queueEntryProvenanceForTrack(trackByOcc(manual0Occ)).has_value());
        NT_VERIFY(!session->queueEntryProvenanceForTrack(trackByOcc(detourOcc)).has_value());
        {
            const auto qProv = session->queueEntryProvenanceForTrack(trackByOcc(radio1Occ));
            NT_VERIFY(qProv.has_value() && qProv->via == "radio" && qProv->run == legacyRun);
        }

        session->restoreEphemeralIds(allEphemeral, allGenerated, legacyRun, {});
        {
            const auto qProv = session->queueEntryProvenanceForTrack(trackByOcc(auto1Occ));
            NT_VERIFY(qProv.has_value() && qProv->via == "autoplay" && qProv->run == legacyRun);
        }

        session->restoreEphemeralIds(allEphemeral, allGenerated, legacyRun, "INVALID VIA!");
        {
            const auto qProv = session->queueEntryProvenanceForTrack(trackByOcc(auto1Occ));
            NT_VERIFY(qProv.has_value() && !qProv->via.has_value() && qProv->run == legacyRun);
        }

        // Verify malformed generated_provenance shapes (non-object, bad run/via, manual/detour/dead rows).
        const Json nullProv(nullptr);
        session->restoreEphemeralIds(allEphemeral, allGenerated, legacyRun, "radio", &nullProv);
        NT_VERIFY(session->autoplayRun().empty());
        const Json corruptProv("corrupt");
        session->restoreEphemeralIds(allEphemeral, allGenerated, legacyRun, "radio", &corruptProv);
        NT_COMPARE(session->autoplayRun(), std::string{});
        {
            const auto qProv = session->queueEntryProvenanceForTrack(trackByOcc(radio1Occ));
            NT_VERIFY(qProv.has_value() && qProv->act == "generated" && !qProv->via.has_value() && !qProv->run.has_value());
        }

        const Json mixedProv{
            {radio1Occ, Json{{"via", "radio"}, {"run", run1}}},
            {radio2Occ, Json{{"via", "org.example.mix"}, {"run", run1}}},
            {auto1Occ, Json{{"via", "autoplay"}, {"run", "playlist_00000000000000000000000001"}}},
            {auto2Occ, Json{{"via", "Bad Via!"}, {"run", run2}}},
            {manual0Occ, Json{{"via", "radio"}, {"run", run1}}},
            {detourOcc, Json{{"via", "radio"}, {"run", run1}}},
            {deadOcc, Json{{"via", "radio"}, {"run", run1}}},
        };
        session->restoreEphemeralIds(allEphemeral, allGenerated, run2, "autoplay", &mixedProv);
        NT_COMPARE(session->autoplayRun(), run2);
        NT_VERIFY(!session->generatedOccurrenceIds().contains(manual0Occ));
        NT_VERIFY(!session->generatedOccurrenceIds().contains(detourOcc));
        NT_VERIFY(!session->generatedOccurrenceIds().contains(deadOcc));
        NT_VERIFY(!session->queueEntryProvenanceForTrack(trackByOcc(manual0Occ)).has_value());
        NT_VERIFY(!session->queueEntryProvenanceForTrack(trackByOcc(detourOcc)).has_value());
        {
            const auto r1 = session->entryProvenanceForTrack(trackByOcc(radio1Occ));
            NT_VERIFY(r1 && r1->act == "listener" && r1->via == "radio" && r1->run == run1);
            const auto r2 = session->entryProvenanceForTrack(trackByOcc(radio2Occ));
            NT_VERIFY(r2 && r2->act == "listener" && r2->via == "org.example.mix" && r2->run == run1);
            // Wrong-prefix run dropped without inheriting another run; valid via retained.
            const auto a1 = session->entryProvenanceForTrack(trackByOcc(auto1Occ));
            NT_VERIFY(a1 && a1->act == "listener" && a1->via == "autoplay" && !a1->run.has_value());
            // Invalid via dropped; valid run retained.
            const auto a2 = session->entryProvenanceForTrack(trackByOcc(auto2Occ));
            NT_VERIFY(a2 && a2->act == "listener" && !a2->via.has_value() && a2->run == run2);
        }
    }

};
NT_MAIN(QueueAutoplayTest)

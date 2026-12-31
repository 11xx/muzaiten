#include "test_runtime_ipc_v2_common.h"
#include "domain/CoreStore.h"

using namespace ipc_v2_test;

void RuntimeIpcV2Test::localArtworkChangesWakeVisibleConsumers()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    NT_VERIFY(fx.start());
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(asBool(client.request(std::string("hello"), {{std::string("client_id"), std::string("local-cover-view")}})[std::string("ok")]));

    const auto folder = joinPath(fx.mediaDir, std::string("Watched"));
    NT_VERIFY(mkpath(folder));
    const auto file = joinPath(folder, std::string("01.wav"));
    NT_VERIFY(writeTaggedWav(file, "Track", "Artist", "Artist", "Album", "2024", "1", 500, 32));
    const auto sidecar = joinPath(folder, std::string("cover.png"));
    NT_VERIFY(writeSolidPng(sidecar, 192, 192, 77, 83, 127));
    const auto key = std::string("visible-cover");
    const auto request = [&](bool resident, const std::string &digest = {}) {
        Json item{{std::string("key"), key}, {std::string("source"), std::string("local")}, {std::string("priority"), std::string("viewport")},
            {std::string("file_path"), file}, {std::string("tier"), 128}, {std::string("resident"), resident}};
        if (resident) item[std::string("content_id")] = digest;
        return client.request(std::string("artwork-sync"), {{std::string("items"), Json::array({item})}, {std::string("idle_ms"), 150}});
    };
    const auto nextResult = [&] {
        client.clearEvents();
        const auto reply = request(false);
        Json result = Json::object();
        const auto pick = [&](const Json &items) {
            for (const auto &v : items) {
                const auto r = asObj(v);
                if (r[std::string("key")] == key && r[std::string("status")] != std::string("pending")) result = r;
            }
            return !result.empty();
        };
        if (!pick(asArr(reply[std::string("results")])))
            client.waitForEvent([&](const Json &ev) {
                return ev[std::string("type")] == std::string("artwork-ready") && pick(asArr(ev[std::string("items")]));
            }, 5000);
        return result;
    };
    const auto changed = [&](const Json &ev) {
        return ev[std::string("type")] == std::string("artwork-sources-changed") && jArrContains(asArr(ev[std::string("keys")]), key);
    };
    const auto first = asStr(nextResult()[std::string("content_id")]);
    NT_COMPARE(first.size(), 64);
    NT_VERIFY(asBool(request(true, first)[std::string("ok")]));
    client.clearEvents();
    NT_VERIFY(writeSolidPng(sidecar, 224, 224, 43, 164, 82));
    NT_VERIFY(client.waitForEvent(changed, 5000));
    const auto second = asStr(nextResult()[std::string("content_id")]);
    NT_COMPARE(second.size(), 64);
    NT_VERIFY(second != first);
    NT_VERIFY(removeFile(sidecar));
    NT_VERIFY(client.waitForEvent(changed, 5000));
    NT_COMPARE(asStr(nextResult()[std::string("status")]), std::string("definitive_missing"));
    NT_VERIFY(asBool(client.request(std::string("artwork-sync"), {{std::string("items"), Json::array()}})[std::string("ok")]));
    NT_VERIFY(writeSolidPng(sidecar, 192, 192, 77, 83, 127));
    NT_VERIFY(client.waitForEvent(changed, 5000));
    NT_COMPARE(asStr(nextResult()[std::string("content_id")]), first);
}

void RuntimeIpcV2Test::artworkSyncDwellAdmissionAndCoalescedReadyPush()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    // Create 12 distinct local album directories with valid covers.
    std::vector<std::string> albumDirs;
    std::vector<std::string> trackPaths;
    for (int i = 0; i < 12; ++i) {
        const std::string dir = joinPath(fx.mediaDir, ("SyncAlbum" + std::to_string(i)));
        NT_VERIFY(mkpath(dir));
        const std::string coverPath = joinPath(dir, std::string("cover.png"));
        NT_VERIFY(writeSolidPng(coverPath, 192, 192,
                              static_cast<std::uint8_t>((30 + i * 19) & 0xFF),
                              static_cast<std::uint8_t>((80 + i * 29) & 0xFF),
                              static_cast<std::uint8_t>((150 + i * 13) & 0xFF)));
        const std::string trackPath = joinPath(dir, std::string("01.wav"));
        NT_VERIFY(writeTaggedWav(trackPath, "Track", "Artist", "AlbumArtist", "Album", "2024", "1", 500,
                               static_cast<std::uint8_t>(0x10 + i)));
        albumDirs.push_back(dir);
        trackPaths.push_back(trackPath);
    }

    JsonIpcClient clientA;
    NT_VERIFY(clientA.connectTo(fx.socketPath));
    const Json helloA = clientA.request(std::string("hello"), {
        {std::string("client_id"), std::string("artwork-sync-a")},
        {std::string("access_tier"), std::string("interactive")},
    });
    NT_VERIFY(jBool(helloA, std::string("ok")));
    NT_VERIFY(jArrContains(jArr(helloA, std::string("v2_capabilities")), std::string("artwork-sync")));

    // Second connected client subscribed to "artwork" — MUST NEVER receive clientA's artwork-ready pushes!
    JsonIpcClient clientB;
    NT_VERIFY(clientB.connectTo(fx.socketPath));
    NT_VERIFY(jBool(clientB.request(std::string("hello"), {{std::string("client_id"), std::string("artwork-sync-b")}}), std::string("ok")));
    NT_VERIFY(jBool(clientB.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("artwork")})},
    }), std::string("subscribed")));
    clientB.clearEvents();

    auto makeLocalSyncItem = [&](const std::string &key, int idx, const std::string &priority, int tier = 256,
                                 bool resident = false, const std::string &contentId = {}) {
        Json obj{
            {std::string("key"), key},
            {std::string("source"), std::string("local")},
            {std::string("priority"), priority},
            {std::string("tier"), tier},
            {std::string("resident"), resident},
            {std::string("file_path"), trackPaths.at(idx)},
        };
        if (!contentId.empty()) obj[std::string("content_id")] = contentId;
        return obj;
    };

    auto collectArtworkReadyItems = [](JsonIpcClient &c, std::unordered_map<std::string, Json> &out, int &pushLinesOut) {
        for (const Json &ev : c.events()) {
            if (jStr(ev, std::string("type")) != std::string("artwork-ready")) continue;
            ++pushLinesOut;
            const Json arr = jArr(ev, std::string("items"));
            for (const Json &v : arr) {
                const Json item = asObj(v);
                out[jStr(item, std::string("key"))] = item;
            }
        }
    };

    // 1. Pre-warm album 0 via legacy artwork-resolve, then verify warm hit returns
    //    synchronously in artwork-sync even when idle_ms == 0 (never blocked by dwell!),
    //    path-only (never bytes_b64), and resident:true triggers batched LRU touch.
    const Json prewarm = clientA.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("local")},
        {std::string("path"), trackPaths.at(0)},
        {std::string("size"), 256},
    });
    NT_VERIFY(jBool(prewarm, std::string("ok")));
    NT_COMPARE(jStr(prewarm, std::string("status")), std::string("ready"));
    const std::string warmContentId = jStr(prewarm, std::string("content_id"));
    const std::string warmPath = jStr(prewarm, std::string("path"));
    NT_VERIFY(!warmContentId.empty());
    NT_VERIFY(!warmPath.empty());

    const Json warmSyncRep = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("warm-0"), 0, std::string("viewport"), 256, /*resident=*/false),
        })},
    });
    NT_VERIFY(jBool(warmSyncRep, std::string("ok")));
    NT_COMPARE(jInt(warmSyncRep, std::string("pending")), 0);
    NT_VERIFY(jInt(warmSyncRep, std::string("touched")) >= 1);
    const Json warmResults = jArr(warmSyncRep, std::string("results"));
    NT_COMPARE(warmResults.size(), 1);
    const Json warmHit = asObj(warmResults.at(0));
    NT_COMPARE(jStr(warmHit, std::string("key")), std::string("warm-0"));
    NT_COMPARE(jStr(warmHit, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(warmHit, std::string("path")), warmPath);
    NT_COMPARE(jStr(warmHit, std::string("content_id")), warmContentId);
    NT_COMPARE(jInt(warmHit, std::string("tier")), 256);
    NT_COMPARE(jBool(warmHit, std::string("opaque")), true);
    NT_VERIFY(warmHit.contains(std::string("avg_rgb")));
    NT_VERIFY(!warmHit.contains(std::string("bytes_b64")));

    // Resident item at the already-touched 256 tier: throttled within 60s -> 0 SQLite touches.
    const Json residentRep = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("res-0"), 0, std::string("viewport"), 256, /*resident=*/true, warmContentId),
        })},
    });
    NT_VERIFY(jBool(residentRep, std::string("ok")));
    NT_COMPARE(jArr(residentRep, std::string("results")).size(), 0);
    NT_COMPARE(jInt(residentRep, std::string("pending")), 0);
    NT_COMPARE(jInt(residentRep, std::string("touched")), 0);

    // Untouched canonical 128 tier materialized during prewarm: resident touch writes once, then throttles.
    const Json residentRep128 = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("res-0-128"), 0, std::string("viewport"), 128, /*resident=*/true, warmContentId),
        })},
    });
    NT_VERIFY(jBool(residentRep128, std::string("ok")));
    NT_COMPARE(jArr(residentRep128, std::string("results")).size(), 0);
    NT_COMPARE(jInt(residentRep128, std::string("pending")), 0);
    NT_VERIFY(jInt(residentRep128, std::string("touched")) >= 1);
    const Json residentRep128Repeat = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("res-0-128"), 0, std::string("viewport"), 128, /*resident=*/true, warmContentId),
        })},
    });
    NT_VERIFY(jBool(residentRep128Repeat, std::string("ok")));
    NT_COMPARE(jInt(residentRep128Repeat, std::string("touched")), 0);

    // Duplicate key in one artwork-sync batch upgrades tier, priority, and resident flag instead of dropping.
    clientA.clearEvents();
    const Json dupUpgradeRep = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            Json::object({
                {std::string("key"), std::string("dup-upgrade-0")},
                {std::string("source"), std::string("local")},
                {std::string("priority"), std::string("prefetch")},
                {std::string("tier"), 64},
                {std::string("resident"), true},
            }),
            makeLocalSyncItem(std::string("dup-upgrade-0"), 0, std::string("critical"), 512, /*resident=*/false),
        })},
    });
    NT_VERIFY(jBool(dupUpgradeRep, std::string("ok")));
    Json dupUpgradeReady = Json::object();
    for (const Json &v : jArr(dupUpgradeRep, std::string("results"))) {
        if (jStr(asObj(v), std::string("key")) == std::string("dup-upgrade-0")) {
            dupUpgradeReady = asObj(v);
        }
    }
    if (dupUpgradeReady.empty()) {
        NT_VERIFY(clientA.waitForEvent([&](const Json &ev) {
            if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
            for (const Json &v : jArr(ev, std::string("items"))) {
                const Json it = asObj(v);
                if (jStr(it, std::string("key")) == std::string("dup-upgrade-0")) {
                    dupUpgradeReady = it;
                    return true;
                }
            }
            return false;
        }, 5000));
    }
    NT_COMPARE(jStr(dupUpgradeReady, std::string("status")), std::string("ready"));
    NT_COMPARE(jInt(dupUpgradeReady, std::string("tier")), 512);
    NT_COMPARE(jStr(dupUpgradeReady, std::string("content_id")), warmContentId);

    // 2. Rapid page flips (< 100 ms dwell, idle_ms == 0) must NOT start cold work for flipped-away P1 items;
    //    dwelling >= 100 ms admits current page and delivers coalesced "artwork-ready" to clientA ONLY!
    clientA.clearEvents();
    clientB.clearEvents();

    // Flip to page 1 (albums 1, 2) with idle_ms = 0.
    const Json flip1 = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("flip-1"), 1, std::string("viewport")),
            makeLocalSyncItem(std::string("flip-2"), 2, std::string("viewport")),
        })},
    });
    NT_VERIFY(jBool(flip1, std::string("ok")));
    NT_COMPARE(jArr(flip1, std::string("results")).size(), 0);
    NT_COMPARE(jInt(flip1, std::string("pending")), 2);

    // Wait 35 ms (< 100 ms dwell), then flip to page 2 (albums 3, 4) with idle_ms = 0.
    NT_WAIT(35);
    const Json flip2 = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("dwell-3"), 3, std::string("viewport")),
            makeLocalSyncItem(std::string("dwell-4"), 4, std::string("viewport")),
        })},
    });
    NT_VERIFY(jBool(flip2, std::string("ok")));
    NT_COMPARE(jArr(flip2, std::string("results")).size(), 0);
    NT_COMPARE(jInt(flip2, std::string("pending")), 2);

    // Wait 35 ms (< 100 ms dwell on page 2): still ZERO artwork-ready pushes should have arrived!
    NT_VERIFY(!clientA.waitForEvent([](const Json &ev) {
        return jStr(ev, std::string("type")) == std::string("artwork-ready");
    }, 35));

    // Now let page 2 dwell past 100 ms (+ decode + 16 ms coalesce) and wait for both dwell-3 and dwell-4!
    std::unordered_map<std::string, Json> readyPage2;
    NT_VERIFY2(clientA.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json item = asObj(v);
            readyPage2[jStr(item, std::string("key"))] = item;
        }
        return readyPage2.contains(std::string("dwell-3")) && readyPage2.contains(std::string("dwell-4"));
    }, 5000), "Expected coalesced artwork-ready push for dwelled P1 items");

    NT_COMPARE(jStr(jVal(readyPage2, std::string("dwell-3")), std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(jVal(readyPage2, std::string("dwell-4")), std::string("status")), std::string("ready"));
    NT_VERIFY(nt::fileExists(jStr(jVal(readyPage2, std::string("dwell-3")), std::string("path"))));
    NT_VERIFY(nt::fileExists(jStr(jVal(readyPage2, std::string("dwell-4")), std::string("path"))));
    NT_VERIFY(!jVal(readyPage2, std::string("dwell-3")).contains(std::string("bytes_b64")));
    NT_VERIFY(!readyPage2.contains(std::string("flip-1")));
    NT_VERIFY(!readyPage2.contains(std::string("flip-2")));

    // Confirm flipped-away albums 1 and 2 were NEVER materialized (still cold miss on warm probe!).
    const Json checkFlipMiss = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("probe-1"), 1, std::string("viewport")),
            makeLocalSyncItem(std::string("probe-2"), 2, std::string("viewport")),
        })},
    });
    NT_VERIFY(jBool(checkFlipMiss, std::string("ok")));
    NT_COMPARE(jArr(checkFlipMiss, std::string("results")).size(), 0);
    // Immediately clear desired set so probe-1/probe-2 don't dwell and materialize.
    NT_VERIFY(jBool(clientA.request(std::string("artwork-sync"), {{std::string("idle_ms"), 0}, {std::string("items"), Json::array()}}), std::string("ok")));

    // Client B MUST have received ZERO artwork-ready pushes!
    NT_VERIFY(!clientB.waitForEvent([](const Json &ev) {
        return jStr(ev, std::string("type")) == std::string("artwork-ready");
    }, 80));

    // Verify idle_ms >= 80 admits a cold P1 cover immediately (no 100 ms dwell wait!).
    clientA.clearEvents();
    ElapsedTimer idleTimer;
    idleTimer.start();
    const Json idleAdmitRep = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 80},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("idle-5"), 5, std::string("viewport")),
        })},
    });
    NT_VERIFY(jBool(idleAdmitRep, std::string("ok")));
    Json idleItem = Json::object();
    NT_VERIFY(clientA.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            if (jStr(it, std::string("key")) == std::string("idle-5")) {
                idleItem = it;
                return true;
            }
        }
        return false;
    }, 3000));
    NT_COMPARE(jStr(idleItem, std::string("status")), std::string("ready"));
    NT_VERIFY(nt::fileExists(jStr(idleItem, std::string("path"))));

    // 3. P0 (critical) starts immediately with 0 ms dwell even while P1 and P2 items exist;
    //    P2 (prefetch) waits until P1 finishes AND idle >= 250 ms.
    clientA.clearEvents();
    const Json prioRep = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("crit-6"), 6, std::string("critical"), 1024),
            makeLocalSyncItem(std::string("view-7"), 7, std::string("viewport"), 256),
            makeLocalSyncItem(std::string("pref-8"), 8, std::string("prefetch"), 256),
        })},
    });
    NT_VERIFY(jBool(prioRep, std::string("ok")));
    NT_COMPARE(jInt(prioRep, std::string("pending")), 3);

    // crit-6 arrives immediately (< 90 ms, before P1 100 ms dwell!) at tier 1024.
    std::unordered_map<std::string, Json> prioReady;
    NT_VERIFY2(clientA.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            prioReady[jStr(it, std::string("key"))] = it;
        }
        return prioReady.contains(std::string("crit-6"));
    }, 3000), "Expected P0 critical cover immediately with 0 ms dwell");
    NT_COMPARE(jStr(jVal(prioReady, std::string("crit-6")), std::string("status")), std::string("ready"));
    NT_COMPARE(jInt(jVal(prioReady, std::string("crit-6")), std::string("tier")), 1024);
    NT_VERIFY(!prioReady.contains(std::string("pref-8")));

    // Eventually view-7 (at >=100 ms dwell) and pref-8 (once P1 done and >=250 ms idle) both arrive!
    NT_VERIFY2(clientA.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            prioReady[jStr(it, std::string("key"))] = it;
        }
        return prioReady.contains(std::string("view-7")) && prioReady.contains(std::string("pref-8"));
    }, 5000), "Expected P1 view-7 and P2 pref-8 to complete after dwell/idle thresholds");
    NT_COMPARE(jStr(jVal(prioReady, std::string("view-7")), std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(jVal(prioReady, std::string("pref-8")), std::string("status")), std::string("ready"));

    // 4. Re-syncing keeps firstSeenMs (no dwell reset!) and dropping keys reconciles cleanly without churning kept keys.
    clientA.clearEvents();
    const Json smooth1 = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("keep-9"), 9, std::string("viewport")),
            makeLocalSyncItem(std::string("drop-10"), 10, std::string("viewport")),
        })},
    });
    NT_VERIFY(jBool(smooth1, std::string("ok")));
    NT_WAIT(55);
    // Keep keep-9 (should preserve firstSeenMs!) and drop drop-10 before dwell expires.
    const Json smooth2 = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("keep-9"), 9, std::string("viewport")),
        })},
    });
    NT_VERIFY(jBool(smooth2, std::string("ok")));
    std::unordered_map<std::string, Json> smoothReady;
    NT_VERIFY2(clientA.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            smoothReady[jStr(it, std::string("key"))] = it;
        }
        return smoothReady.contains(std::string("keep-9"));
    }, 3000), "Expected keep-9 to complete without dwell reset");
    NT_COMPARE(jStr(jVal(smoothReady, std::string("keep-9")), std::string("status")), std::string("ready"));
    NT_VERIFY(!smoothReady.contains(std::string("drop-10")));

    // Also test dropping queued unstarted admitted jobs (burst with idle_ms=80, immediately narrow to 1 kept key).
    std::vector<std::string> burstTracks;
    Json burstItems = Json::array();
    for (int i = 0; i < 16; ++i) {
        const std::string bDir = joinPath(fx.mediaDir, ("BurstAlbum" + std::to_string(i)));
        NT_VERIFY(mkpath(bDir));
        NT_VERIFY(writeSolidPng(joinPath(bDir, std::string("cover.png")), 512, 512,
                              static_cast<std::uint8_t>(i * 15), static_cast<std::uint8_t>(255 - i * 11), 100));
        const std::string bTrack = joinPath(bDir, std::string("01.wav"));
        NT_VERIFY(writeTaggedWav(bTrack, "Burst", "A", "AA", "B", "2024", "1", 500,
                               static_cast<std::uint8_t>(0x30 + i)));
        burstTracks.push_back(bTrack);
        burstItems.push_back(Json::object({
            {std::string("key"), ("burst-" + std::to_string(i))},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("viewport")},
            {std::string("tier"), 256},
            {std::string("file_path"), bTrack},
        }));
    }
    clientA.clearEvents();
    const Json burstRep1 = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 80},
        {std::string("items"), burstItems},
    });
    NT_VERIFY(jBool(burstRep1, std::string("ok")));
    // Immediately keep only burst-15 (last queued item) and drop burst-0..burst-14!
    const Json burstRep2 = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 80},
        {std::string("items"), Json::array({burstItems.at(15)})},
    });
    NT_VERIFY(jBool(burstRep2, std::string("ok")));

    std::unordered_map<std::string, Json> burstOutcomes;
    int burstPushLines = 0;
    NT_VERIFY2(clientA.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            burstOutcomes[jStr(it, std::string("key"))] = it;
        }
        return burstOutcomes.contains(std::string("burst-15"));
    }, 5000), "Expected kept burst-15 to finish cleanly");
    NT_WAIT(50);
    collectArtworkReadyItems(clientA, burstOutcomes, burstPushLines);
    NT_COMPARE(jStr(jVal(burstOutcomes, std::string("burst-15")), std::string("status")), std::string("ready"));
    // At least several unstarted dropped items should have been canceled cleanly with "superseded"!
    int supersededCount = 0;
    for (int i = 0; i < 15; ++i) {
        const std::string k = ("burst-" + std::to_string(i));
        if (jStr(jVal(burstOutcomes, k), std::string("status")) == std::string("superseded")) {
            ++supersededCount;
        }
    }
    NT_VERIFY2(supersededCount >= 1,
             fmtArg1("Expected at least 1 queued unstarted burst item superseded, got %1", std::to_string(supersededCount)).c_str());

    // 5. Client disconnect cleans up its desired set and coalescing state cleanly (album 11 never decodes!).
    {
        JsonIpcClient clientC;
        NT_VERIFY(clientC.connectTo(fx.socketPath));
        NT_VERIFY(jBool(clientC.request(std::string("hello"), {{std::string("client_id"), std::string("artwork-sync-c")}}), std::string("ok")));
        const Json cSync = clientC.request(std::string("artwork-sync"), {
            {std::string("idle_ms"), 0},
            {std::string("items"), Json::array({
                makeLocalSyncItem(std::string("disc-11"), 11, std::string("viewport")),
            })},
        });
        NT_VERIFY(jBool(cSync, std::string("ok")));
        NT_COMPARE(jInt(cSync, std::string("pending")), 1);
        clientC.close();
    }
    // Wait past the 100 ms dwell window; album 11 MUST NOT have been decoded after clientC disconnected!
    NT_WAIT(180);
    const Json checkDiscMiss = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("check-11"), 11, std::string("viewport")),
        })},
    });
    NT_VERIFY(jBool(checkDiscMiss, std::string("ok")));
    NT_COMPARE(jArr(checkDiscMiss, std::string("results")).size(), 0);
    NT_VERIFY(jBool(clientA.request(std::string("artwork-sync"), {{std::string("idle_ms"), 0}, {std::string("items"), Json::array()}}), std::string("ok")));

    // Client B still received ZERO artwork-ready pushes across the entire test!
    NT_VERIFY(!clientB.waitForEvent([](const Json &ev) {
        return jStr(ev, std::string("type")) == std::string("artwork-ready");
    }, 50));

    // Directory-only local sync item (file_path == directory, empty coverless album dir)
    // must classify cleanly as definitive_missing (not transient_missing).
    const std::string emptyAlbDir = joinPath(fx.mediaDir, std::string("SyncEmptyAlbum"));
    NT_VERIFY(mkpath(emptyAlbDir));
    clientA.clearEvents();
    const Json emptyDirSync = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 80},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("empty-dir")},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("viewport")},
            {std::string("tier"), 256},
            {std::string("file_path"), emptyAlbDir},
            {std::string("directory"), emptyAlbDir},
        })})},
    });
    NT_VERIFY(jBool(emptyDirSync, std::string("ok")));
    Json emptyDirRes = Json::object();
    NT_VERIFY(clientA.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            if (jStr(it, std::string("key")) == std::string("empty-dir")) {
                emptyDirRes = it;
                return true;
            }
        }
        return false;
    }, 3000));
    NT_COMPARE(jStr(emptyDirRes, std::string("status")), std::string("definitive_missing"));

    // Clean shutdown.
    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("artwork-sync-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
}


void RuntimeIpcV2Test::artworkCoreCrossServiceResolutionPrecedence()
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(/*publishSelection=*/true));
    NT_VERIFY(fx.corePath.has_value());

    // Album One has cover1 (gradient seed 1); Album Two starts with NO cover.
    std::string cover1Bytes;
    const std::string cover1Path = joinPath(fx.album1Dir, std::string("cover.png"));
    NT_VERIFY(writeGradientCoverPng(cover1Path, 160, 160, 1, &cover1Bytes));
    const std::string cover1Sha = std::string(
        nt::sha256Hex(cover1Bytes));

    // Add two extra albums (Album Three & Album Four) that will be scanned into Core
    // and then removed from disk to simulate retired/unmatched Core-only releases!
    const std::string album3Dir = joinPath(fx.mediaDir, std::string("ArtistGamma/AlbumThree"));
    const std::string album4Dir = joinPath(fx.mediaDir, std::string("ArtistDelta/AlbumFour"));
    NT_VERIFY(mkpath(album3Dir));
    NT_VERIFY(mkpath(album4Dir));
    const std::string track5Path = joinPath(album3Dir, std::string("01-sim.wav"));
    const std::string track6Path = joinPath(album4Dir, std::string("01-miss.wav"));
    NT_VERIFY(writeTaggedWav(track5Path, "SimTrack", "Artist Gamma", "Artist Gamma", "Album Three", "2023", "1/1", 1500, 0x55));
    NT_VERIFY(writeTaggedWav(track6Path, "MissTrack", "Artist Delta", "Artist Delta", "Album Four", "2024", "1/1", 1500, 0x66));

    // Start Inline Core runtime so we share the exact Core owner cleanly.
    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->runtimeIpcV2();
    NT_VERIFY(ipc != nullptr);

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {{std::string("client_id"), std::string("core-art-prec")}}), std::string("ok")));

    // Scan local library into Core so all four albums have real recording_*/file_* entities.
    NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const Json st = client.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok")) && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object()
            && jInt(st, std::string("pending_fill_count")) == 0;
    }, 15000));

    // Verify Runtime JSON payloads emit recording_id (and release_id when held) for Core-backed tracks.
    std::string rec1, rel1, rec3, rec5, rec6;
    NT_VERIFY(nt::waitFor([&] {
        const Json tracksRep = client.request(std::string("library-tracks"));
        for (const Json &v : jArr(tracksRep, std::string("tracks"))) {
            const Json t = asObj(v);
            const std::string title = jStr(t, std::string("title"));
            if (title == std::string("Aurora")) {
                rec1 = jStr(t, std::string("recording_id"));
                rel1 = jStr(t, std::string("release_id"));
            }
            if (title == std::string("Cobalt")) rec3 = jStr(t, std::string("recording_id"));
            if (title == std::string("SimTrack")) rec5 = jStr(t, std::string("recording_id"));
            if (title == std::string("MissTrack")) rec6 = jStr(t, std::string("recording_id"));
        }
        return rec1.starts_with(std::string("recording_")) && rec3.starts_with(std::string("recording_"))
            && rec5.starts_with(std::string("recording_")) && rec6.starts_with(std::string("recording_"));
    }, 10000));

    // Remove Album Three & Album Four files from disk so they act as retired Core-only tracks.
    NT_VERIFY(removeFile(track5Path));
    NT_VERIFY(removeFile(track6Path));

    // 1. Trigger cold display of Album One via artwork-sync (critical -> immediate admission).
    client.clearEvents();
    const Json coldSync = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("alb1")},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("critical")},
            {std::string("tier"), 256},
            {std::string("file_path"), fx.track1Path},
            {std::string("directory"), fx.album1Dir},
            {std::string("recording_id"), rec1},
            {std::string("release_id"), rel1},
        })})},
    });
    NT_VERIFY(jBool(coldSync, std::string("ok")));
    Json alb1Ready = Json::object();
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            if (jStr(it, std::string("key")) == std::string("alb1") && jStr(it, std::string("status")) == std::string("ready")) {
                alb1Ready = it;
                return true;
            }
        }
        return false;
    }, 5000));
    NT_COMPARE(jStr(alb1Ready, std::string("content_id")), cover1Sha);

    // Wait for async post-delivery signing -> batched AdmitArtworkObservations to crystallize into Core!
    CoreStore::SubjectArtworkResolution crystallized;
    NT_VERIFY(nt::waitFor([&] {
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto res = core->resolveArtworkForSubject(rec1, rel1, true);
        if (!res || res->direct.empty()) return false;
        crystallized = *res;
        return res->direct.front().sha256Hex == cover1Sha
            && !res->direct.front().paletteBytes.empty()
            && !res->direct.front().placeholderBytes.empty();
    }, 8000));

    // 2. Retired/unmatched "core:<rec1>" row hits Core depicted-by sha256 in ArtworkStore synchronously
    //    AND returns palette + placeholder hex!
    const Json coreDirectRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("core:") + rec1},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("viewport")},
            {std::string("tier"), 256},
            {std::string("recording_id"), rec1},
        })})},
    });
    NT_VERIFY(jBool(coreDirectRep, std::string("ok")));
    const Json coreDirectItem = findSyncResultByKey(coreDirectRep, std::string("core:") + rec1);
    NT_COMPARE(jStr(coreDirectItem, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(coreDirectItem, std::string("content_id")), cover1Sha);
    NT_VERIFY(!jStr(coreDirectItem, std::string("palette")).empty());
    NT_VERIFY(!jStr(coreDirectItem, std::string("placeholder")).empty());

    // 3. Local file's own art ALWAYS beats Core!
    //    Put a distinct cover2 in Album Two, warm it, then ask artwork-sync for Album Two
    //    while passing recording_id = rec1 (whose Core art is cover1).
    std::string cover2Bytes;
    const std::string cover2Path = joinPath(fx.album2Dir, std::string("cover.png"));
    NT_VERIFY(writeGradientCoverPng(cover2Path, 160, 160, 7, &cover2Bytes));
    const std::string cover2Sha = std::string(
        nt::sha256Hex(cover2Bytes));
    NT_VERIFY(cover2Sha != cover1Sha);

    client.clearEvents();
    NT_VERIFY(jBool(client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("alb2-warm")},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("critical")},
            {std::string("tier"), 256},
            {std::string("file_path"), fx.track3Path},
            {std::string("directory"), fx.album2Dir},
        })})},
    }), std::string("ok")));
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            if (jStr(it, std::string("key")) == std::string("alb2-warm") && jStr(it, std::string("status")) == std::string("ready")) {
                return true;
            }
        }
        return false;
    }, 5000));

    const Json localWinsRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("alb2-vs-core")},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("viewport")},
            {std::string("tier"), 256},
            {std::string("file_path"), fx.track3Path},
            {std::string("directory"), fx.album2Dir},
            {std::string("recording_id"), rec1},
        })})},
    });
    NT_VERIFY(jBool(localWinsRep, std::string("ok")));
    const Json localWinsItem = findSyncResultByKey(localWinsRep, std::string("alb2-vs-core"));
    NT_COMPARE(jStr(localWinsItem, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(localWinsItem, std::string("content_id")), cover2Sha);

    // 4. Core 1-hop similar-cover fallback:
    //    Sign a JPEG-reencoded copy of cover1 (different sha256, PDQ-close!) and admit it
    //    for retired Core recording rec5 (not in ArtworkStore). Requesting "core:<rec5>" must
    //    traverse similar-cover -> cover1 in ArtworkStore and return "ready" with cover1Sha!
    const auto simJpegBytes = makeGradientCoverJpegBytes(160, 160, 1);
    NT_VERIFY(!simJpegBytes.empty());
    muzaiten::artwork::ArtworkSignerClient signer;
    const auto simSigned = signer.sign(simJpegBytes);
    NT_VERIFY2(simSigned.ok, simSigned.error.c_str());
    NT_VERIFY(simSigned.sha256Hex != cover1Sha);

    const auto missJpegBytes = makeGradientCoverJpegBytes(160, 160, 42);
    const auto missSigned = signer.sign(missJpegBytes);
    NT_VERIFY2(missSigned.ok, missSigned.error.c_str());
    signer.shutdown();

    const std::string simRecId = rec5;
    const std::string missRecId = rec6;
    {
        AdmitArtworkObservation simObs;
        simObs.recording = simRecId;
        simObs.sourceKind = AdmitArtworkObservation::SourceKind::Account;
        simObs.service = "test-ext";
        simObs.artworkKey = "sim-cover-key";
        simObs.sha256 = simSigned.sha256;
        simObs.width = simSigned.width;
        simObs.height = simSigned.height;
        simObs.format = simSigned.format;
        simObs.pdq = simSigned.pdq2;
        simObs.hasPdq = simSigned.hasPdq && simSigned.pdqBalanced;
        simObs.placeholder = simSigned.placeholder;
        simObs.palette = simSigned.palette;
        simObs.at = nowEpochMs();

        AdmitArtworkObservation missObs;
        missObs.recording = missRecId;
        missObs.sourceKind = AdmitArtworkObservation::SourceKind::Account;
        missObs.service = "test-ext";
        missObs.artworkKey = "miss-cover-key";
        missObs.sha256 = missSigned.sha256;
        missObs.width = missSigned.width;
        missObs.height = missSigned.height;
        missObs.format = missSigned.format;
        missObs.pdq = missSigned.pdq2;
        missObs.hasPdq = missSigned.hasPdq && missSigned.pdqBalanced;
        missObs.placeholder = missSigned.placeholder;
        missObs.palette = missSigned.palette;
        missObs.at = nowEpochMs();

        ipc->onSignedArtworkObservationReady(std::move(simObs));
        ipc->onSignedArtworkObservationReady(std::move(missObs));
        ipc->flushSignedArtworkObservationsNow();
        NT_VERIFY(nt::waitFor([&] {
            const auto core = CoreStore::openReusableReader(*fx.corePath);
            if (!core) return false;
            const auto simRes = core->resolveArtworkForSubject(simRecId, {}, true);
            const auto missRes = core->resolveArtworkForSubject(missRecId, {}, true);
            return simRes && !simRes->direct.empty() && !simRes->similarNeighbors.empty()
                && missRes && !missRes->direct.empty();
        }, 8000));
    }

    const std::string simKey = std::string("core:") + rec5;
    const std::string missKey = std::string("core:") + rec6;
    const Json simAndMissRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            Json::object({
                {std::string("key"), simKey},
                {std::string("source"), std::string("local")},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
                {std::string("recording_id"), rec5},
            }),
            Json::object({
                {std::string("key"), missKey},
                {std::string("source"), std::string("local")},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
                {std::string("recording_id"), rec6},
            }),
        })},
    });
    NT_VERIFY(jBool(simAndMissRep, std::string("ok")));
    const Json simItem = findSyncResultByKey(simAndMissRep, simKey);
    NT_COMPARE(jStr(simItem, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(simItem, std::string("content_id")), cover1Sha);
    NT_VERIFY(!jStr(simItem, std::string("palette")).empty());
    NT_VERIFY(!jStr(simItem, std::string("placeholder")).empty());

    const Json missItem = findSyncResultByKey(simAndMissRep, missKey);
    NT_COMPARE(jStr(missItem, std::string("status")), std::string("missing"));
    NT_VERIFY(!jStr(missItem, std::string("palette")).empty());
    NT_VERIFY(!jStr(missItem, std::string("placeholder")).empty());

    // 5. Core localFilePaths fallback + immediate "pending" with palette/placeholder!
    //    Clear ArtworkStore so cover1 is no longer cached. Request "core:<rec1>":
    //    - Must immediately return status "pending" WITH palette + placeholder hex in artwork-sync reply!
    //    - Must then recover cover1 from rec1's localFilePaths (track1Path) and push "ready"!
    NT_VERIFY(jBool(client.request(std::string("artwork-cache-clear")), std::string("ok")));
    client.clearEvents();
    const std::string coreRecKey = std::string("core:") + rec1;
    const Json coreRecoverRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 100},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), coreRecKey},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("critical")},
            {std::string("tier"), 256},
            {std::string("recording_id"), rec1},
        })})},
    });
    NT_VERIFY(jBool(coreRecoverRep, std::string("ok")));
    const Json pendingItem = findSyncResultByKey(coreRecoverRep, coreRecKey);
    NT_COMPARE(jStr(pendingItem, std::string("status")), std::string("pending"));
    NT_VERIFY(!jStr(pendingItem, std::string("palette")).empty());
    NT_VERIFY(!jStr(pendingItem, std::string("placeholder")).empty());

    Json recoveredItem = Json::object();
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            if (jStr(it, std::string("key")) == coreRecKey && jStr(it, std::string("status")) == std::string("ready")) {
                recoveredItem = it;
                return true;
            }
        }
        return false;
    }, 5000));
    NT_COMPARE(jStr(recoveredItem, std::string("content_id")), cover1Sha);
    NT_VERIFY(!jStr(recoveredItem, std::string("palette")).empty());
    NT_VERIFY(!jStr(recoveredItem, std::string("placeholder")).empty());

    // 6. Core localFilePaths warm hit (even for a recording without depicted-by in Core):
    //    Re-warm Album Two locally without waiting for Core, then request "core:<rec3>" -> hits localFilePaths warm!
    //    (Note: rec3 has local file track3Path whose cover2 is now warmed.)
    client.clearEvents();
    NT_VERIFY(jBool(client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("alb2-rewarm")},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("critical")},
            {std::string("tier"), 256},
            {std::string("file_path"), fx.track3Path},
            {std::string("directory"), fx.album2Dir},
        })})},
    }), std::string("ok")));
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            if (jStr(it, std::string("key")) == std::string("alb2-rewarm") && jStr(it, std::string("status")) == std::string("ready")) {
                return true;
            }
        }
        return false;
    }, 5000));
    const Json localFallbackRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("core:") + rec3},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("viewport")},
            {std::string("tier"), 256},
            {std::string("recording_id"), rec3},
        })})},
    });
    NT_VERIFY(jBool(localFallbackRep, std::string("ok")));
    const Json localFallbackItem = findSyncResultByKey(localFallbackRep, std::string("core:") + rec3);
    NT_COMPARE(jStr(localFallbackItem, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(localFallbackItem, std::string("content_id")), cover2Sha);

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::artworkPostDeliverySigningAndScanHoldback()
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(/*publishSelection=*/true));
    NT_VERIFY(fx.corePath.has_value());

    std::string coverBytes;
    const std::string coverPath = joinPath(fx.album1Dir, std::string("cover.png"));
    NT_VERIFY(writeGradientCoverPng(coverPath, 160, 160, 19, &coverBytes));
    const std::string coverSha = std::string(
        nt::sha256Hex(coverBytes));

    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->runtimeIpcV2();
    NT_VERIFY(ipc != nullptr);

    // Scan local library into Core to obtain a real held recording_id.
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {{std::string("client_id"), std::string("core-art-holdback")}}), std::string("ok")));
    NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const Json st = client.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok")) && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object()
            && jInt(st, std::string("pending_fill_count")) == 0;
    }, 15000));

    std::string heldRecQ;
    NT_VERIFY(nt::waitFor([&] {
        const Json tracksRep = client.request(std::string("library-tracks"));
        for (const Json &v : jArr(tracksRep, std::string("tracks"))) {
            const Json t = asObj(v);
            if (jStr(t, std::string("title")) == std::string("Aurora")) {
                heldRecQ = jStr(t, std::string("recording_id"));
            }
        }
        return heldRecQ.starts_with(std::string("recording_"));
    }, 10000));
    const std::string heldRec = heldRecQ;
    client.close();

    // 1. Simulate active library scan: hold back Core crystallization while signing completes.
    ipc->m_artworkScanHoldbackOverride = true;

    RuntimeIpcV2::ArtworkSignJob job;
    job.origin = RuntimeIpcV2::ArtworkSignJob::Origin::LocalSidecar;
    job.expectedSha256Hex = coverSha;
    job.localSourcePath = (coverPath);
    job.recordingId = heldRec;
    // The job identifies the bytes delivered to the client, even if the same path is reused.
    for (const bool remove : {false, true}) {
        if (remove) NT_VERIFY(removeFile(coverPath));
        else NT_VERIFY(writeGradientCoverPng(coverPath, 160, 160, 91));
        ipc->enqueuePostDeliveryArtworkSigning(job);
        NT_VERIFY(!ipc->m_inFlightArtworkSignKeys.empty());
        NT_TRY_VERIFY_WITH_TIMEOUT(ipc->m_inFlightArtworkSignKeys.empty(), 5000);
        NT_VERIFY(ipc->m_pendingArtworkObservations.empty());
        NT_VERIFY(ipc->m_submittedArtworkSignKeys.empty());
        ipc->m_deferredArtworkSigns.clear();
    }
    const auto restoreCover = [&] {
        LocalFile file(coverPath);
        return file.open(OpenWriteOnly | OpenTruncate) && file.write(coverBytes) == coverBytes.size();
    };
    NT_VERIFY(restoreCover());
    {
        std::scoped_lock lock(ipc->m_artworkSignMutex);
        ipc->m_artworkSignerBinOverride = "/usr/bin/false";
    }
    ipc->enqueuePostDeliveryArtworkSigning(job);
    NT_TRY_VERIFY_WITH_TIMEOUT(ipc->m_inFlightArtworkSignKeys.empty(), 5000);
    NT_VERIFY(ipc->m_pendingArtworkObservations.empty());
    NT_VERIFY(!ipc->m_deferredArtworkSigns.empty());
    {
        std::scoped_lock lock(ipc->m_artworkSignMutex);
        ipc->m_artworkSignerBinOverride.clear();
    }
    NT_TRY_VERIFY_WITH_TIMEOUT(([&] {
        if (ipc->m_inFlightArtworkSignKeys.empty()) {
            ipc->enqueuePostDeliveryArtworkSigning(job);
        }
        return ipc->m_pendingArtworkObservations.size() == 1;
    })(), 5000);
    ipc->onCoreCatalogueBound();
    ipc->m_artworkScanHoldbackOverride = false;
    ipc->flushSignedArtworkObservationsNow();
    NT_VERIFY(ipc->m_pendingArtworkObservations.empty());
    NT_VERIFY(ipc->m_inFlightArtworkSignKeys.empty());
    NT_VERIFY(ipc->m_submittedArtworkSignKeys.empty());
    ipc->m_artworkScanHoldbackOverride = true;
    ipc->enqueuePostDeliveryArtworkSigning(job);
    NT_TRY_COMPARE_WITH_TIMEOUT(ipc->m_pendingArtworkObservations.size(), std::size_t{1}, 5000);
    NT_VERIFY(removeFile(coverPath));
    ipc->m_artworkScanHoldbackOverride = false;
    ipc->flushSignedArtworkObservationsNow();
    NT_VERIFY(ipc->m_pendingArtworkObservations.empty());
    NT_VERIFY(ipc->m_inFlightArtworkSignKeys.empty());
    NT_VERIFY(ipc->m_submittedArtworkSignKeys.empty());
    ipc->m_deferredArtworkSigns.clear();
    ipc->m_artworkScanHoldbackOverride = true;
    NT_VERIFY(restoreCover());
    ipc->enqueuePostDeliveryArtworkSigning(std::move(job));

    // Also enqueue an unheld orphan recording: must be skipped cleanly without aborting the batch!
    RuntimeIpcV2::ArtworkSignJob orphanJob;
    orphanJob.origin = RuntimeIpcV2::ArtworkSignJob::Origin::LocalSidecar;
    orphanJob.expectedSha256Hex = coverSha;
    orphanJob.localSourcePath = (coverPath);
    orphanJob.recordingId = TypeId::mint("recording").format();
    ipc->enqueuePostDeliveryArtworkSigning(std::move(orphanJob));

    // Wait for background signer thread to deliver the signed observation for heldRec.
    NT_VERIFY(nt::waitFor([&] {
        return !ipc->m_pendingArtworkObservations.empty();
    }, 5000));

    // Wait past the 250 ms coalesce window: Core MUST still NOT hold any artwork while scan is active!
    NT_WAIT(400);
    {
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        NT_VERIFY(core.has_value());
        const auto res = core->resolveArtworkForSubject(heldRec, {}, true);
        NT_VERIFY(res.has_value());
        NT_VERIFY(res->direct.empty());
    }
    NT_COMPARE(ipc->m_pendingArtworkObservations.size(), std::size_t{1});

    // 2. End active library scan -> flush must automatically crystallize into Core!
    ipc->m_artworkScanHoldbackOverride = false;
    ipc->maybeFlushSignedArtworkObservations();

    NT_VERIFY(nt::waitFor([&] {
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto res = core->resolveArtworkForSubject(heldRec, {}, true);
        return res && !res->direct.empty()
            && res->direct.front().sha256Hex == coverSha
            && !res->direct.front().placeholderBytes.empty()
            && !res->direct.front().paletteBytes.empty();
    }, 5000));
    NT_VERIFY(ipc->m_pendingArtworkObservations.empty());

    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::artworkColdLocalBeatsWarmCoreAndBatchHardening()
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(/*publishSelection=*/true));
    NT_VERIFY(fx.corePath.has_value());

    // Album One: cover1 (will be warmed & crystallized into Core on rec1/rel1).
    std::string cover1Bytes;
    const std::string cover1Path = joinPath(fx.album1Dir, std::string("cover.png"));
    NT_VERIFY(writeGradientCoverPng(cover1Path, 160, 160, 11, &cover1Bytes));
    const std::string cover1Sha = std::string(
        nt::sha256Hex(cover1Bytes));

    // Album Two: distinct cover2 (will remain COLD in ArtworkStore for Case A!).
    std::string cover2Bytes;
    const std::string cover2Path = joinPath(fx.album2Dir, std::string("cover.png"));
    NT_VERIFY(writeGradientCoverPng(cover2Path, 160, 160, 29, &cover2Bytes));
    const std::string cover2Sha = std::string(
        nt::sha256Hex(cover2Bytes));
    NT_VERIFY(cover2Sha != cover1Sha);

    // Album Three: NO local artwork at all (will remain COLD in ArtworkStore for Case B!).
    const std::string album3Dir = joinPath(fx.mediaDir, std::string("ArtistGamma/AlbumThreeNoArt"));
    NT_VERIFY(mkpath(album3Dir));
    const std::string track5Path = joinPath(album3Dir, std::string("01-bare.wav"));
    NT_VERIFY(writeTaggedWav(track5Path, "BareTrack", "Artist Gamma", "Artist Gamma", "Album Three", "2024", "1/1", 1500, 0x77));

    // Album Four: distinct cover4 (will remain COLD for artwork-resolve check!).
    const std::string album4Dir = joinPath(fx.mediaDir, std::string("ArtistDelta/AlbumFourColdResolve"));
    NT_VERIFY(mkpath(album4Dir));
    const std::string track6Path = joinPath(album4Dir, std::string("01-cold-resolve.wav"));
    NT_VERIFY(writeTaggedWav(track6Path, "ColdResolveTrack", "Artist Delta", "Artist Delta", "Album Four", "2024", "1/1", 1500, 0x88));
    std::string cover4Bytes;
    NT_VERIFY(writeGradientCoverPng(joinPath(album4Dir, std::string("cover.png")), 160, 160, 47, &cover4Bytes));
    const std::string cover4Sha = std::string(
        nt::sha256Hex(cover4Bytes));
    NT_VERIFY(cover4Sha != cover1Sha && cover4Sha != cover2Sha);

    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->runtimeIpcV2();
    NT_VERIFY(ipc != nullptr);

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {{std::string("client_id"), std::string("cold-local-test")}}), std::string("ok")));

    NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const Json st = client.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok")) && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object()
            && jInt(st, std::string("pending_fill_count")) == 0;
    }, 15000));

    std::string rec1, rel1, rec3, rec5;
    NT_VERIFY(nt::waitFor([&] {
        const Json tracksRep = client.request(std::string("library-tracks"));
        for (const Json &v : jArr(tracksRep, std::string("tracks"))) {
            const Json t = asObj(v);
            const std::string title = jStr(t, std::string("title"));
            if (title == std::string("Aurora")) {
                rec1 = jStr(t, std::string("recording_id"));
                rel1 = jStr(t, std::string("release_id"));
            }
            if (title == std::string("Cobalt")) rec3 = jStr(t, std::string("recording_id"));
            if (title == std::string("BareTrack")) rec5 = jStr(t, std::string("recording_id"));
        }
        return rec1.starts_with(std::string("recording_")) && rec3.starts_with(std::string("recording_")) && rec5.starts_with(std::string("recording_"));
    }, 10000));

    // Warm Album One and wait until cover1 is crystallized in Core (so Core has warm art + palette + placeholder for rec1).
    client.clearEvents();
    NT_VERIFY(jBool(client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("warm-core-seed")},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("critical")},
            {std::string("tier"), 256},
            {std::string("file_path"), fx.track1Path},
            {std::string("directory"), fx.album1Dir},
            {std::string("recording_id"), rec1},
            {std::string("release_id"), rel1},
        })})},
    }), std::string("ok")));
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            if (jStr(asObj(v), std::string("key")) == std::string("warm-core-seed")) return true;
        }
        return false;
    }, 5000));
    NT_VERIFY(nt::waitFor([&] {
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto res = core->resolveArtworkForSubject(rec1, rel1, true);
        return res && !res->direct.empty() && res->direct.front().sha256Hex == cover1Sha
            && !res->direct.front().paletteBytes.empty() && !res->direct.front().placeholderBytes.empty();
    }, 8000));

    // B2 Case A: COLD local file (Album Two, NOT warmed in ArtworkStore!) with its OWN cover2,
    // queried with recording_id=rec1 (whose cover1 IS warm in ArtworkStore & Core).
    // Must return "pending" with Core palette/placeholder hints and then decode & deliver cover2Sha!
    client.clearEvents();
    const Json coldLocalWithArtSync = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("cold-local-has-own-art")},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("critical")},
            {std::string("tier"), 256},
            {std::string("file_path"), fx.track3Path},
            {std::string("directory"), fx.album2Dir},
            {std::string("recording_id"), rec1},
        })})},
    });
    NT_VERIFY(jBool(coldLocalWithArtSync, std::string("ok")));
    const Json caseASyncItem = findSyncResultByKey(coldLocalWithArtSync, std::string("cold-local-has-own-art"));
    NT_COMPARE(jStr(caseASyncItem, std::string("status")), std::string("pending"));
    NT_VERIFY(!jStr(caseASyncItem, std::string("palette")).empty());
    NT_VERIFY(!jStr(caseASyncItem, std::string("placeholder")).empty());

    Json caseAReady = Json::object();
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            if (jStr(it, std::string("key")) == std::string("cold-local-has-own-art")) {
                caseAReady = it;
                return true;
            }
        }
        return false;
    }, 5000));
    NT_COMPARE(jStr(caseAReady, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(caseAReady, std::string("content_id")), cover2Sha);

    // Also verify artwork-resolve on a COLD local file with its own cover4 beats warm Core cover1!
    const Json coldResolveRep = client.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("local")},
        {std::string("priority"), std::string("critical")},
        {std::string("size"), 256},
        {std::string("path"), track6Path},
        {std::string("directory"), album4Dir},
        {std::string("recording_id"), rec1},
    });
    NT_VERIFY(jBool(coldResolveRep, std::string("ok")));
    NT_COMPARE(jStr(coldResolveRep, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(coldResolveRep, std::string("content_id")), cover4Sha);

    // B2 Case B: COLD local file (Album Three, NO embedded/sidecar cover!) queried with recording_id=rec1.
    // Must return "pending" (with hints), finish local resolve definitive-missing, and fall back to Core cover1Sha!
    client.clearEvents();
    const Json coldLocalNoArtSync = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("cold-local-no-own-art")},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("critical")},
            {std::string("tier"), 256},
            {std::string("file_path"), track5Path},
            {std::string("directory"), album3Dir},
            {std::string("recording_id"), rec1},
        })})},
    });
    NT_VERIFY(jBool(coldLocalNoArtSync, std::string("ok")));
    const Json caseBSyncItem = findSyncResultByKey(coldLocalNoArtSync, std::string("cold-local-no-own-art"));
    NT_COMPARE(jStr(caseBSyncItem, std::string("status")), std::string("pending"));
    NT_VERIFY(!jStr(caseBSyncItem, std::string("palette")).empty());
    NT_VERIFY(!jStr(caseBSyncItem, std::string("placeholder")).empty());

    Json caseBReady = Json::object();
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            if (jStr(it, std::string("key")) == std::string("cold-local-no-own-art")) {
                caseBReady = it;
                return true;
            }
        }
        return false;
    }, 5000));
    NT_COMPARE(jStr(caseBReady, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(caseBReady, std::string("content_id")), cover1Sha);

    // NB3: One bad observation (unheld recording) in a multi-item batch must NOT drop valid sibling observations!
    const auto nb3Jpeg1 = makeGradientCoverJpegBytes(160, 160, 61);
    const auto nb3Jpeg2 = makeGradientCoverJpegBytes(160, 160, 73);
    muzaiten::artwork::ArtworkSignerClient signer;
    const auto nb3Sig1 = signer.sign(nb3Jpeg1);
    const auto nb3Sig2 = signer.sign(nb3Jpeg2);
    NT_VERIFY(nb3Sig1.ok && nb3Sig2.ok);
    signer.shutdown();

    const auto makeObs = [](const std::string &recId, const muzaiten::artwork::ArtworkSignResult &s,
                            const std::string &key) {
        AdmitArtworkObservation obs;
        obs.recording = recId;
        obs.sourceKind = AdmitArtworkObservation::SourceKind::Account;
        obs.service = "test-ext";
        obs.artworkKey = key;
        obs.sha256 = s.sha256;
        obs.width = s.width;
        obs.height = s.height;
        obs.format = s.format;
        obs.pdq = s.pdq2;
        obs.hasPdq = s.hasPdq && s.pdqBalanced;
        obs.placeholder = s.placeholder;
        obs.palette = s.palette;
        obs.at = nowEpochMs();
        return obs;
    };

    ipc->m_artworkScanHoldbackOverride = true;
    const std::string kGood1 = "nb3-good-1";
    const std::string kBad = "nb3-bad-unheld";
    const std::string kGood2 = "nb3-good-2";
    ipc->m_inFlightArtworkSignKeys.insert(kGood1);
    ipc->m_inFlightArtworkSignKeys.insert(kBad);
    ipc->m_inFlightArtworkSignKeys.insert(kGood2);
    ipc->onSignedArtworkObservationReady(makeObs(rec3, nb3Sig1, "nb3-k1"), kGood1);
    ipc->onSignedArtworkObservationReady(makeObs(TypeId::mint("recording").format(), nb3Sig1, "nb3-bad"), kBad);
    ipc->onSignedArtworkObservationReady(makeObs(rec5, nb3Sig2, "nb3-k2"), kGood2);
    ipc->m_artworkScanHoldbackOverride = false;
    ipc->flushSignedArtworkObservationsNow();

    NT_VERIFY(nt::waitFor([&] {
        if (!ipc->m_pendingArtworkObservations.empty() || ipc->m_artworkObservationSubmitInFlight) return false;
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto r3 = core->resolveArtworkForSubject(rec3, {}, true);
        const auto r5 = core->resolveArtworkForSubject(rec5, {}, true);
        return r3 && !r3->direct.empty() && r5 && !r5->direct.empty();
    }, 8000));
    NT_VERIFY(ipc->m_submittedArtworkSignKeys.contains(kGood1));
    NT_VERIFY(ipc->m_submittedArtworkSignKeys.contains(kGood2));
    NT_VERIFY(!ipc->m_submittedArtworkSignKeys.contains(kBad));
    NT_VERIFY(!ipc->m_inFlightArtworkSignKeys.contains(kBad));

    // NB5: Extension artwork with a signed CDN URL artworkRef must NEVER persist the raw URL into Core!
    const auto nb5Jpeg = makeGradientCoverJpegBytes(160, 160, 91);
    const std::string nb5Qa(reinterpret_cast<const char *>(nb5Jpeg.data()), static_cast<std::size_t>(nb5Jpeg.size()));
    const std::string nb5Sha = std::string(
        nt::sha256Hex(nb5Qa));
    RuntimeIpcV2::ArtworkSignJob urlJob;
    urlJob.origin = RuntimeIpcV2::ArtworkSignJob::Origin::Extension;
    urlJob.expectedSha256Hex = nb5Sha;
    urlJob.extensionId = "cdn-ext";
    urlJob.artworkRef = "https://cdn.example.invalid/art/cover.jpg?token=TOPSECRET_SIG&expires=9999999";
    urlJob.recordingId = rec5;
    urlJob.rawBytes = nb5Jpeg;
    ipc->enqueuePostDeliveryArtworkSigning(std::move(urlJob));

    NT_VERIFY(nt::waitFor([&] {
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto r5 = core->resolveArtworkForSubject(rec5, {}, true);
        if (!r5) return false;
        for (const auto &a : r5->direct) {
            if (a.sha256Hex == nb5Sha) return true;
        }
        return false;
    }, 8000));

    // Verify no record body anywhere in Core contains the signed CDN URL or token!
    {
        auto qdb = muzaiten::native::SqliteDb::open(std::filesystem::path(fx.corePath->filePath()));
        NT_VERIFY(qdb.has_value());
        auto q = qdb->prepare("SELECT body FROM record WHERE kind='evidence'");
        NT_VERIFY(q.has_value());
        while (true) {
            auto r = q->step();
            NT_VERIFY(r.has_value());
            if (!*r) break;
            const auto bodyView = q->columnBlobView(0); const std::string body(reinterpret_cast<const char *>(bodyView.data()), bodyView.size());
            NT_VERIFY(!body.contains("TOPSECRET_SIG"));
            NT_VERIFY(!body.contains("cdn.example.invalid"));
        }
    }

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::extensionArtworkDownsizedTargetSideAndDigestIntegrity()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    fx.selectEndpoint();

    // Generate a genuine 256x256 JPEG variant and a distinct 1200x1200 descriptor sha256.
    const auto jpg256Vec = makeGradientCoverJpegBytes(256, 256, 42);
    NT_VERIFY(!jpg256Vec.empty());
    const std::string jpg256Bytes(reinterpret_cast<const char *>(jpg256Vec.data()),
                                 static_cast<std::size_t>(jpg256Vec.size()));
    const std::string jpg256Sha = std::string(
        nt::sha256Hex(jpg256Bytes));
    const std::string descriptor1200Sha = std::string(
        nt::sha256Hex(std::string("fake-1200px-canonical-cover")));
    NT_VERIFY(jpg256Sha != descriptor1200Sha);

    const std::string jpg256Path = joinPath(fx.tempDir.path(), std::string("variant_256.jpg"));
    {
        LocalFile f(jpg256Path);
        NT_VERIFY(f.open(OpenWriteOnly | OpenTruncate));
        NT_COMPARE(f.write(jpg256Bytes), jpg256Bytes.size());
    }

    const std::string extId = std::string("fixture.ipc.downsized");
    const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(manifestDir.path()));
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("downsized_artwork_helper.py"));
    const std::string fetchLogPath = joinPath(fx.tempDir.path(), std::string("downsized_fetch.log"));
    const auto pyLit = [](const std::string &s) {
        return jsonStringInner(s);
    };
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/python3
import hashlib, json, os, pathlib, sys

LOG_PATH = pathlib.Path(%1)
JPG_256_PATH = pathlib.Path(%2)
DESC_1200_SHA = %3

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
next_id = 0
pending = {}
staged = {}

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.downsized", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-ds", "name": "Downsized Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "resource.fetch"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            items = [
                {
                    "ref": {"service": "dssvc", "item": "recording", "key": "trk-valid-256"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "artwork": {"ref": "art-valid-256", "w": 1200, "h": 1200, "sha256": DESC_1200_SHA},
                    "fields": {"title": "Downsized Valid Track", "duration_ms": 180000},
                    "listing": {"service": "dssvc", "item": "recording", "key": "trk-valid-256",
                                "scope": "public", "playable": True},
                },
                {
                    "ref": {"service": "dssvc", "item": "recording", "key": "trk-corrupt-256"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "artwork": {"ref": "art-corrupt-256", "w": 1200, "h": 1200, "sha256": DESC_1200_SHA},
                    "fields": {"title": "Downsized Corrupt Track", "duration_ms": 190000},
                    "listing": {"service": "dssvc", "item": "recording", "key": "trk-corrupt-256",
                                "scope": "public", "playable": True},
                },
            ]
            reply(msg["id"], **context, items=items, next=None, total_count=2)
        elif method == "resource.fetch":
            ticket = params.get("ticket", "")
            ref = params.get("ref", "")
            cache_dir = pathlib.Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
            rel = f"staged/{ticket}.jpg"
            full = cache_dir / rel
            full.parent.mkdir(parents=True, exist_ok=True)
            data = JPG_256_PATH.read_bytes()
            full.write_bytes(data)
            staged[ticket] = full
            actual_sha = hashlib.sha256(data).hexdigest()
            reported_sha = ("0" * 64) if ref == "art-corrupt-256" else actual_sha
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"fetch:{ref}:target_side={params.get('target_side')}\n")
            reply(msg["id"], **context, ticket=ticket, path=rel, mime="image/jpeg",
                  size=len(data), sha256=reported_sha)
        elif method == "resource.consumed":
            ticket = params.get("ticket", "")
            p = staged.pop(ticket, None)
            if p is not None:
                p.unlink(missing_ok=True)
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"consumed:{ticket}\n")
            reply(msg["id"], **context, ticket=ticket, released=True)
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY"); script = fmtArg3(script, pyLit(fetchLogPath), pyLit(jpg256Path), pyLit(descriptor1200Sha));
        const std::string bytes = script;
        NT_COMPARE(py.write(bytes), bytes.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Fixture Downsized Artwork")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("resource.fetch")})},
            {std::string("services"), Json::array({std::string("dssvc")})},
            {std::string("service_items"), Json::object({
                {std::string("recording"), Json::object({
                    {std::string("service"), std::string("dssvc")},
                    {std::string("item"), std::string("recording")},
                    {std::string("playable"), true},
                })},
            })},
            {std::string("destinations"), Json::array({Json::object({
                {std::string("id"), std::string("home")},
                {std::string("label"), std::string("Home")},
            })})},
        };
        LocalFile mf(manifestDir.filePath(extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    NT_TRY_VERIFY(runtime.isReady());
    auto *app = runtime.inlineRuntime();
    NT_VERIFY(app != nullptr && app->extensionHost() != nullptr);

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("downsized-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    const Json enRep = admin.request(std::string("extensions-enable"), {{std::string("id"), extId}});
    NT_VERIFY2(jBool(enRep, std::string("ok")), std::string(jDump(enRep)).c_str());
    const Json connRep = admin.request(std::string("extensions-connect"), {{std::string("id"), extId}});
    NT_VERIFY2(jBool(connRep, std::string("ok")), std::string(jDump(connRep)).c_str());
    NT_VERIFY(waitForExtensionCatalogueReady(admin, extId));

    const Json openRep = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), extId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(jBool(openRep, std::string("ok")));
    const std::string routeId = jStr(openRep, std::string("route_id"));
    const Json browseRep = admin.request(std::string("extension-catalogue-browse"), {
        {std::string("route_id"), routeId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(jBool(browseRep, std::string("ok")));
    const std::string connId = jStr(jObj(browseRep, std::string("session")), std::string("connection_id"));
    const Json items = jArr(browseRep, std::string("items"));
    NT_COMPARE(items.size(), 2);
    const std::string validHandle = jStr(jObj(asObj(items.at(0)), std::string("artwork")), std::string("handle"));
    NT_VERIFY(!validHandle.empty());

    // 1. Catalogue artwork with 1200 px descriptor sha256/dimensions fetched at target_side=256
    //    must succeed when staged 256 px JPEG matches file.sha256!
    const Json validRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("route_id"), routeId},
        {std::string("artwork_handle"), validHandle},
        {std::string("size"), 256},
        {std::string("delivery"), std::string("path")},
    }, 10000);
    NT_VERIFY2(jBool(validRep, std::string("ok")),
             std::string(jDump(validRep)).c_str());
    NT_COMPARE(jStr(validRep, std::string("status")), std::string("ready"));
    NT_COMPARE(jInt(validRep, std::string("tier")), 256);
    NT_COMPARE(jStr(validRep, std::string("content_id")), jpg256Sha);
    NT_VERIFY(nt::fileExists(jStr(validRep, std::string("path"))));

    const auto readLog = [&fetchLogPath]() {
        LocalFile f(fetchLogPath);
        return f.open(OpenReadOnly) ? std::string(f.readAll()) : std::string{};
    };
    NT_TRY_VERIFY(readLog().contains(std::string("consumed:")));
    NT_COMPARE(countSubstr(readLog(), std::string("fetch:art-valid-256:target_side=256")), 1);

    // 2. Second resolve for the same item hits the warm ArtworkStore alias without re-fetching!
    const Json warmRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("route_id"), routeId},
        {std::string("artwork_handle"), validHandle},
        {std::string("size"), 256},
        {std::string("delivery"), std::string("path")},
    }, 10000);
    NT_VERIFY(jBool(warmRep, std::string("ok")));
    NT_COMPARE(jStr(warmRep, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(warmRep, std::string("content_id")), jpg256Sha);
    NT_COMPARE(countSubstr(readLog(), std::string("fetch:art-valid-256:target_side=256")), 1);

    // 3. Corrupted file.sha256 at target_side=256 MUST still fail with resource_digest_mismatch!
    std::string corruptErr;
    bool corruptDone = false;
    const auto reqId = app->extensionHost()->requestTrackArtworkBytes(
        extId, connId, "art-corrupt-256",
        [&](ExtensionArtwork::VerifiedBytes verified, std::string err) {
            NT_VERIFY(verified.encoded.empty());
            corruptErr = std::string(err);
            corruptDone = true;
        },
        descriptor1200Sha, /*targetTier=*/256, /*highPriority=*/true);
    NT_VERIFY(reqId != 0);
    NT_TRY_VERIFY_WITH_TIMEOUT(corruptDone, 10000);
    NT_COMPARE(corruptErr, std::string("resource_digest_mismatch"));
    NT_COMPARE(countSubstr(readLog(), std::string("fetch:art-corrupt-256:target_side=256")), 1);
    NT_COMPARE(countSubstr(readLog(), std::string("consumed:")), 1); // corrupt staged file is never consumed!

    admin.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::scanConfigExcludedDirectoriesPersistenceAndReset()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    fx.selectEndpoint();

    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    NT_TRY_VERIFY(runtime.isReady());

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    const Json helloRep = admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("scan-excl-admin")},
        {std::string("access_tier"), std::string("admin")},
    });
    NT_VERIFY(jBool(helloRep, std::string("ok")));

    // 1. hello includes built-in default excluded_directories.
    const Json defaultExcl = jArr(jObj(helloRep, std::string("scan_config")), std::string("excluded_directories"));
    NT_VERIFY(jArrContains(defaultExcl, std::string(".Trash")));
    NT_VERIFY(jArrContains(defaultExcl, std::string(".Trash-*")));
    NT_VERIFY(jArrContains(defaultExcl, std::string("lost+found")));
    NT_VERIFY(jArrContains(defaultExcl, std::string("$RECYCLE.BIN")));

    // Subscribe to domain events so we verify scan_config deltas.
    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    NT_VERIFY(jBool(subscriber.request(std::string("hello"), {{std::string("client_id"), std::string("scan-excl-sub")}}), std::string("ok")));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("library")})},
    }), std::string("ok")));
    subscriber.clearEvents();

    // 2. Persist custom list (with normalization + deduplication) and verify delta.
    const Json customRep = admin.request(std::string("library-scan-config"), {
        {std::string("excluded_directories"), Json::array({
            std::string(" tmp-* "), std::string("/archive/old/"), std::string("tmp-*"), std::string(""), std::string("///"),
        })},
    });
    NT_VERIFY(jBool(customRep, std::string("ok")));
    const Json expectedCustom = Json::array({std::string("tmp-*"), std::string("archive/old")});
    NT_COMPARE(jArr(customRep, std::string("excluded_directories")), expectedCustom);

    Json deltaConfig = Json::object();
    NT_VERIFY(subscriber.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("delta")) return false;
        if (jStr(ev, std::string("domain")) != std::string("library")) return false;
        if (!jArrContains(jArr(ev, std::string("changed_keys")), std::string("scan_config"))) return false;
        deltaConfig = jObj(ev, std::string("scan_config"));
        return true;
    }, 5000));
    NT_COMPARE(jArr(deltaConfig, std::string("excluded_directories")), expectedCustom);
    NT_VERIFY(subscriber.waitForEvent([&](const Json &ev) {
        return jStr(ev, std::string("type")) == std::string("delta")
            && jStr(ev, std::string("domain")) == std::string("library")
            && jArrContains(jArr(ev, std::string("changed_keys")), std::string("library"));
    }, 5000));

    // 3. Explicit empty list [] persists as [] and does NOT resurrect defaults on hello.
    subscriber.clearEvents();
    const Json emptyRep = admin.request(std::string("library-scan-config"), {
        {std::string("excluded_directories"), Json::array()},
    });
    NT_VERIFY(jBool(emptyRep, std::string("ok")));
    NT_COMPARE(jArr(emptyRep, std::string("excluded_directories")), Json::array());

    Json emptyDeltaConfig = Json::object();
    NT_VERIFY(subscriber.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("delta")) return false;
        if (jStr(ev, std::string("domain")) != std::string("library")) return false;
        if (!jArrContains(jArr(ev, std::string("changed_keys")), std::string("scan_config"))) return false;
        emptyDeltaConfig = jObj(ev, std::string("scan_config"));
        return true;
    }, 5000));
    NT_COMPARE(jArr(emptyDeltaConfig, std::string("excluded_directories")), Json::array());
    NT_VERIFY(subscriber.waitForEvent([&](const Json &ev) {
        return jStr(ev, std::string("type")) == std::string("delta")
            && jStr(ev, std::string("domain")) == std::string("library")
            && jArrContains(jArr(ev, std::string("changed_keys")), std::string("library"));
    }, 5000));

    const Json helloAfterEmpty = admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("scan-excl-admin")},
        {std::string("access_tier"), std::string("admin")},
    });
    NT_VERIFY(jBool(helloAfterEmpty, std::string("ok")));
    NT_COMPARE(jArr(jObj(helloAfterEmpty, std::string("scan_config")), std::string("excluded_directories")),
             Json::array());

    // 4. reset_excluded_directories: true restores defaults and emits delta.
    subscriber.clearEvents();
    const Json resetRep = admin.request(std::string("library-scan-config"), {
        {std::string("reset_excluded_directories"), true},
    });
    NT_VERIFY(jBool(resetRep, std::string("ok")));
    NT_COMPARE(jArr(resetRep, std::string("excluded_directories")), defaultExcl);

    Json resetDeltaConfig = Json::object();
    NT_VERIFY(subscriber.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("delta")) return false;
        if (jStr(ev, std::string("domain")) != std::string("library")) return false;
        if (!jArrContains(jArr(ev, std::string("changed_keys")), std::string("scan_config"))) return false;
        resetDeltaConfig = jObj(ev, std::string("scan_config"));
        return true;
    }, 5000));
    NT_COMPARE(jArr(resetDeltaConfig, std::string("excluded_directories")), defaultExcl);
    NT_VERIFY(subscriber.waitForEvent([&](const Json &ev) {
        return jStr(ev, std::string("type")) == std::string("delta")
            && jStr(ev, std::string("domain")) == std::string("library")
            && jArrContains(jArr(ev, std::string("changed_keys")), std::string("library"));
    }, 5000));

    // 5. Invalid types are rejected cleanly.
    NT_COMPARE(jStr(admin.request(std::string("library-scan-config"), {
        {std::string("excluded_directories"), std::string("not-an-array")},
    }), std::string("code")), std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("library-scan-config"), {
        {std::string("excluded_directories"), Json::array({123})},
    }), std::string("code")), std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("library-scan-config"), {
        {std::string("reset_excluded_directories"), std::string("true")},
    }), std::string("code")), std::string("invalid-request"));

    subscriber.close();
    admin.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::queuePlayConfigAndExtensionQueueSemantics()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");

    const std::string extId = std::string("fixture.ipc.qplay");
    const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(manifestDir.path()));
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("ipc_qplay_helper.py"));
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/python3
import json, sys

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
next_id = 0
pending = {}

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

def make_track(key, title):
    return {
        "ref": {"service": "qsvc", "item": "recording", "key": key},
        "subject_kind": "recording",
        "scope": "public",
        "fields": {"title": title, "duration_ms": 180000},
        "listing": {"service": "qsvc", "item": "recording", "key": key, "scope": "public", "playable": True},
    }

ALBUM_ITEM = {
    "ref": {"service": "qsvc", "item": "release", "key": "alb-1"},
    "subject_kind": "release",
    "scope": "public",
    "fields": {"title": "Ext Album One"},
}

MIX_ITEM = {
    "ref": {"service": "qsvc", "item": "playlist", "key": "mix-1"},
    "subject_kind": "playlist",
    "scope": "public",
    "fields": {"title": "Ext Generated Mix"},
}

HOME_ITEMS = [
    make_track("trk-a", "Ext Track A"),
    make_track("trk-b", "Ext Track B"),
    ALBUM_ITEM,
    MIX_ITEM,
]

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.qplay", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-qplay", "name": "Queue Play Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "media.resolve", "actions"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            reply(msg["id"], **context, items=HOME_ITEMS, next=None, total_count=len(HOME_ITEMS))
        elif method == "catalogue.detail":
            ref = params.get("ref") or {}
            key = ref.get("key")
            if key == "alb-1":
                reply(msg["id"], **context, item=ALBUM_ITEM,
                      items=[make_track("alb-t1", "Album Track 1"), make_track("alb-t2", "Album Track 2")],
                      next=None, collection_kind="finite")
            elif key == "mix-1":
                reply(msg["id"], **context, item=MIX_ITEM,
                      items=[make_track("mix-t1", "Mix Track 1"), make_track("mix-t2", "Mix Track 2")],
                      next="mix-page-2", collection_kind="generated")
            else:
                send("reply", id=msg["id"], error=dict(context, code="not_found"))
        elif method == "actions.invoke":
            subj = params.get("subject") or {}
            binding = {
                "action": params.get("action"),
                "route_serial": params.get("route_serial"),
                "subject": subj,
            }
            if subj.get("key") == "alb-1":
                reply(msg["id"], **context, binding=binding, kind="play-now",
                      collection_kind="finite",
                      items=[
                          {"item": "alb-t1", "title": "Album Track 1", "artist": "Ext Artist", "duration_ms": 180000},
                          {"item": "alb-t2", "title": "Album Track 2", "artist": "Ext Artist", "duration_ms": 185000},
                      ])
            elif subj.get("key") == "mix-1":
                reply(msg["id"], **context, binding=binding, kind="play-now",
                      collection_kind="generated", is_dynamic=True, next="mix-page-2",
                      items=[
                          {"item": "mix-t1", "title": "Mix Track 1", "artist": "Mix Artist", "duration_ms": 170000},
                          {"item": "mix-t2", "title": "Mix Track 2", "artist": "Mix Artist", "duration_ms": 175000},
                      ])
            else:
                send("reply", id=msg["id"], error=dict(context, code="not_found"))
        elif method == "media.resolve":
            continue
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY");
        NT_COMPARE(py.write(script), script.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Fixture Queue Play")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("media.resolve"), std::string("actions")})},
            {std::string("services"), Json::array({std::string("qsvc")})},
            {std::string("service_items"), Json::object({
                {std::string("recording"), Json::object({{std::string("service"), std::string("qsvc")}, {std::string("item"), std::string("recording")}, {std::string("playable"), true}})},
                {std::string("release"), Json::object({{std::string("service"), std::string("qsvc")}, {std::string("item"), std::string("release")}})},
                {std::string("playlist"), Json::object({{std::string("service"), std::string("qsvc")}, {std::string("item"), std::string("playlist")}})},
            })},
            {std::string("actions"), Json::array({
                Json::object({
                    {std::string("id"), std::string("play-collection")},
                    {std::string("label"), std::string("Play now")},
                    {std::string("placement"), std::string("extensions-menu")},
                    {std::string("input"), std::string("none")},
                    {std::string("catalogue"), Json::object({{std::string("outcome"), std::string("play-now")}})},
                }),
            })},
            {std::string("destinations"), Json::array({
                Json::object({{std::string("id"), std::string("home")}, {std::string("label"), std::string("Home")}}),
            })},
        };
        LocalFile mf(manifestDir.filePath(extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    const Json helloRep = admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("qplay-admin")},
        {std::string("access_tier"), std::string("admin")},
    });
    NT_VERIFY(jBool(helloRep, std::string("ok")));

    // 1. hello returns default queue_play_config.
    const Json defaultCfg = jObj(helloRep, std::string("queue_play_config"));
    NT_COMPARE(jStr(defaultCfg, std::string("items")), std::string("append"));
    NT_COMPARE(jStr(defaultCfg, std::string("collections")), std::string("replace"));

    // 2. queue-play-config validates, persists, and emits queue delta.
    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    NT_VERIFY(jBool(subscriber.request(std::string("hello"), {{std::string("client_id"), std::string("qplay-sub")}}), std::string("ok")));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("queue")})},
    }), std::string("ok")));
    subscriber.clearEvents();

    NT_COMPARE(jStr(admin.request(std::string("queue-play-config"), {{std::string("items"), std::string("bogus")}}), std::string("code")), std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("queue-play-config"), {{std::string("collections"), 42}}), std::string("code")), std::string("invalid-request"));

    const Json setRep = admin.request(std::string("queue-play-config"), {
        {std::string("items"), std::string("replace")},
        {std::string("collections"), std::string("append")},
    });
    NT_VERIFY2(jBool(setRep, std::string("ok")), std::string(jDump(setRep)).c_str());
    NT_COMPARE(jStr(setRep, std::string("items")), std::string("replace"));
    NT_COMPARE(jStr(setRep, std::string("collections")), std::string("append"));
    NT_COMPARE(jStr(jObj(setRep, std::string("queue_play_config")), std::string("items")), std::string("replace"));
    NT_COMPARE(jStr(jObj(setRep, std::string("queue_play_config")), std::string("collections")), std::string("append"));

    Json deltaCfg = Json::object();
    NT_VERIFY(subscriber.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("delta")) return false;
        if (jStr(ev, std::string("domain")) != std::string("queue")) return false;
        if (!jArrContains(jArr(ev, std::string("changed_keys")), std::string("queue_play_config"))) return false;
        deltaCfg = jObj(ev, std::string("queue_play_config"));
        return true;
    }, 5000));
    NT_COMPARE(jStr(deltaCfg, std::string("items")), std::string("replace"));
    NT_COMPARE(jStr(deltaCfg, std::string("collections")), std::string("append"));

    const Json helloAfterSet = admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("qplay-admin")},
        {std::string("access_tier"), std::string("admin")},
    });
    NT_COMPARE(jStr(jObj(helloAfterSet, std::string("queue_play_config")), std::string("items")), std::string("replace"));
    NT_COMPARE(jStr(jObj(helloAfterSet, std::string("queue_play_config")), std::string("collections")), std::string("append"));

    // Restore defaults for default-semantics verification.
    NT_VERIFY(jBool(admin.request(std::string("queue-play-config"), {
        {std::string("items"), std::string("append")},
        {std::string("collections"), std::string("replace")},
    }), std::string("ok")));

    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY2(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), extId}}), std::string("ok")),
             "extensions-enable failed");
    NT_VERIFY2(jBool(admin.request(std::string("extensions-connect"), {{std::string("id"), extId}}), std::string("ok")),
             "extensions-connect failed");
    NT_VERIFY2(waitForExtensionCatalogueReady(admin, extId),
             "Fixture qplay catalogue did not become ready");

    const Json openRep = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), extId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(jBool(openRep, std::string("ok")));
    const std::string routeId = jStr(openRep, std::string("route_id"));
    const Json pageRep = admin.request(std::string("extension-catalogue-browse"), {
        {std::string("route_id"), routeId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(jBool(pageRep, std::string("ok")));
    const std::int64_t pageSerial = jInt64(pageRep, std::string("serial"), 0);
    NT_VERIFY(pageSerial > 0);

    // 3. Extension track play_now appends by default and jumps to existing without duplicating.
    NT_VERIFY(jBool(admin.request(std::string("queue-replace"), {{std::string("paths"), Json::array({fx.track1Path})}}), std::string("ok")));
    const auto playExtTrackA = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("serial"), pageSerial},
        {std::string("action"), std::string("play_now")},
        {std::string("detail"), false},
        {std::string("rows"), Json::array({0})},
    });
    NT_VERIFY2(jBool(playExtTrackA, std::string("ok")), std::string(jDump(playExtTrackA)).c_str());
    auto q = admin.request(std::string("queue"));
    auto qTracks = jArr(q, std::string("tracks"));
    NT_COMPARE(qTracks.size(), 2);
    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("path")), fx.track1Path);
    NT_COMPARE(jStr(asObj(qTracks.at(1)), std::string("path")), ("muzaiten-ext:" + extId + "/trk-a"));
    NT_COMPARE(jInt(q, std::string("index")), 1);

    const auto playExtTrackB = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("serial"), pageSerial},
        {std::string("action"), std::string("play_now")},
        {std::string("detail"), false},
        {std::string("rows"), Json::array({1})},
    });
    NT_VERIFY(jBool(playExtTrackB, std::string("ok")));
    q = admin.request(std::string("queue"));
    NT_COMPARE(jArr(q, std::string("tracks")).size(), 3);
    NT_COMPARE(jInt(q, std::string("index")), 2);

    // Clicking trk-a again jumps to index 1 without duplicating.
    const auto replayExtTrackA = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("serial"), pageSerial},
        {std::string("action"), std::string("play_now")},
        {std::string("detail"), false},
        {std::string("rows"), Json::array({0})},
    });
    NT_VERIFY(jBool(replayExtTrackA, std::string("ok")));
    q = admin.request(std::string("queue"));
    NT_COMPARE(jArr(q, std::string("tracks")).size(), 3);
    NT_COMPARE(jInt(q, std::string("index")), 1);

    // 4. Extension album (release / play-collection) appends by default and replaces with placement: "replace".
    const auto playAlbumDefault = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("serial"), pageSerial},
        {std::string("action"), std::string("play-collection")},
        {std::string("detail"), false},
        {std::string("rows"), Json::array({2})},
    });
    NT_VERIFY2(jBool(playAlbumDefault, std::string("ok")),
             std::string(jDump(playAlbumDefault)).c_str());
    q = admin.request(std::string("queue"));
    qTracks = jArr(q, std::string("tracks"));
    NT_COMPARE(qTracks.size(), 5);
    NT_COMPARE(jStr(asObj(qTracks.at(3)), std::string("path")), ("muzaiten-ext:" + extId + "/alb-t1"));
    NT_COMPARE(jStr(asObj(qTracks.at(4)), std::string("path")), ("muzaiten-ext:" + extId + "/alb-t2"));
    NT_COMPARE(jInt(q, std::string("index")), 3);

    const auto playAlbumReplace = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("serial"), pageSerial},
        {std::string("action"), std::string("play-collection")},
        {std::string("detail"), false},
        {std::string("rows"), Json::array({2})},
        {std::string("placement"), std::string("replace")},
    });
    NT_VERIFY(jBool(playAlbumReplace, std::string("ok")));
    q = admin.request(std::string("queue"));
    qTracks = jArr(q, std::string("tracks"));
    NT_COMPARE(qTracks.size(), 2);
    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("path")), ("muzaiten-ext:" + extId + "/alb-t1"));
    NT_COMPARE(jInt(q, std::string("index")), 0);

    // 5. Extension playlist/mix (collection_kind: "generated") appends without continuation on placement: "append",
    //    and replaces with dynamic continuation by default.
    NT_VERIFY(jBool(admin.request(std::string("queue-replace"), {{std::string("paths"), Json::array({fx.track1Path})}}), std::string("ok")));
    const auto playMixAppend = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("serial"), pageSerial},
        {std::string("action"), std::string("play-collection")},
        {std::string("detail"), false},
        {std::string("rows"), Json::array({3})},
        {std::string("placement"), std::string("append")},
    });
    NT_VERIFY2(jBool(playMixAppend, std::string("ok")),
             std::string(jDump(playMixAppend)).c_str());
    q = admin.request(std::string("queue"));
    qTracks = jArr(q, std::string("tracks"));
    NT_COMPARE(qTracks.size(), 3);
    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("path")), fx.track1Path);
    NT_COMPARE(jStr(asObj(qTracks.at(1)), std::string("path")), ("muzaiten-ext:" + extId + "/mix-t1"));
    NT_COMPARE(jInt(q, std::string("index")), 1);
    NT_VERIFY(!jBool(q, std::string("dynamic_queue_has_more")));
    NT_COMPARE(jStr(q, std::string("queue_continuation_kind")), std::string("none"));

    const auto playMixDefault = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("serial"), pageSerial},
        {std::string("action"), std::string("play-collection")},
        {std::string("detail"), false},
        {std::string("rows"), Json::array({3})},
    });
    NT_VERIFY2(jBool(playMixDefault, std::string("ok")),
             std::string(jDump(playMixDefault)).c_str());
    q = admin.request(std::string("queue"));
    qTracks = jArr(q, std::string("tracks"));
    NT_COMPARE(qTracks.size(), 2);
    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("path")), ("muzaiten-ext:" + extId + "/mix-t1"));
    NT_COMPARE(jInt(q, std::string("index")), 0);
    NT_VERIFY(jBool(q, std::string("dynamic_queue_has_more")));
    NT_COMPARE(jStr(q, std::string("queue_continuation_kind")), std::string("generated"));

    // 6. Changing queue.play.items = "replace" makes default play_now replace the queue.
    NT_VERIFY(jBool(admin.request(std::string("queue-play-config"), {{std::string("items"), std::string("replace")}}), std::string("ok")));
    const auto playTrackReplaceMode = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("serial"), pageSerial},
        {std::string("action"), std::string("play_now")},
        {std::string("detail"), false},
        {std::string("rows"), Json::array({0})},
    });
    NT_VERIFY(jBool(playTrackReplaceMode, std::string("ok")));
    q = admin.request(std::string("queue"));
    qTracks = jArr(q, std::string("tracks"));
    NT_COMPARE(qTracks.size(), 1);
    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("path")), ("muzaiten-ext:" + extId + "/trk-a"));
    NT_COMPARE(jInt(q, std::string("index")), 0);

    // 7. Local play-file and playlist-play respect placement and queue-play-config identically.
    NT_VERIFY(jBool(admin.request(std::string("queue-play-config"), {
        {std::string("items"), std::string("append")},
        {std::string("collections"), std::string("replace")},
    }), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("play-file"), {{std::string("path"), fx.track1Path}}), std::string("ok")));
    q = admin.request(std::string("queue"));
    NT_COMPARE(jArr(q, std::string("tracks")).size(), 2);
    NT_COMPARE(jInt(q, std::string("index")), 1);

    NT_VERIFY(jBool(admin.request(std::string("play-file"), {
        {std::string("path"), fx.track2Path},
        {std::string("placement"), std::string("replace")},
    }), std::string("ok")));
    q = admin.request(std::string("queue"));
    NT_COMPARE(jArr(q, std::string("tracks")).size(), 1);
    NT_COMPARE(jStr(asObj(jArr(q, std::string("tracks")).at(0)), std::string("path")), fx.track2Path);

    const Json plCreate = admin.request(std::string("playlist-create"), {
        {std::string("name"), std::string("Local Append Test")},
        {std::string("paths"), Json::array({fx.track1Path, fx.track2Path})},
    });
    NT_VERIFY(jBool(plCreate, std::string("ok")));
    const std::int64_t plId = jInt64(plCreate, std::string("id"));
    NT_VERIFY(plId > 0);
    const Json plAppend = admin.request(std::string("playlist-play"), {
        {std::string("id"), plId},
        {std::string("index"), 1},
        {std::string("placement"), std::string("append")},
    });
    NT_VERIFY2(jBool(plAppend, std::string("ok")), std::string(jDump(plAppend)).c_str());
    q = admin.request(std::string("queue"));
    NT_COMPARE(jArr(q, std::string("tracks")).size(), 3);
    NT_COMPARE(jInt(q, std::string("index")), 2);

    subscriber.close();
    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
}

void RuntimeIpcV2Test::artworkCoreLowerTierFallbackAndTransientExtensionMiss()
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(/*publishSelection=*/true));
    NT_VERIFY(fx.corePath.has_value());

    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->runtimeIpcV2();
    NT_VERIFY(ipc != nullptr);

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {{std::string("client_id"), std::string("core-lower-tier-test")}}), std::string("ok")));

    NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const Json st = client.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok")) && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object()
            && jInt(st, std::string("pending_fill_count")) == 0;
    }, 15000));

    std::string rec1, rel1, rec3;
    NT_VERIFY(nt::waitFor([&] {
        const Json tracksRep = client.request(std::string("library-tracks"));
        for (const Json &v : jArr(tracksRep, std::string("tracks"))) {
            const Json t = asObj(v);
            const std::string title = jStr(t, std::string("title"));
            if (title == std::string("Aurora")) {
                rec1 = jStr(t, std::string("recording_id"));
                rel1 = jStr(t, std::string("release_id"));
            }
            if (title == std::string("Cobalt")) {
                rec3 = jStr(t, std::string("recording_id"));
            }
        }
        return rec1.starts_with(std::string("recording_")) && rec3.starts_with(std::string("recording_"));
    }, 10000));

    // Ingest a 256px extension cover into ArtworkStore (so only tier <= 256 exists on disk)
    // and crystallize depicted-by (sha256 + placeholder + palette) in Core for rec1/rel1.
    const auto ytmBytes = makeGradientCoverJpegBytes(256, 256, 23);
    NT_VERIFY(!ytmBytes.empty());
    muzaiten::artwork::ArtworkSignerClient signer;
    const auto ytmSigned = signer.sign(ytmBytes);
    NT_VERIFY2(ytmSigned.ok, ytmSigned.error.c_str());
    signer.shutdown();
    const std::string ytmSha = std::string(ytmSigned.sha256Hex);

    std::atomic_bool ingestDone{false};
    std::atomic_bool ingestOk{false};
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "conn-1", "ytm-home-card-ref",
        ytmBytes, ytmSigned.sha256Hex, 256, /*allowNowPlaying1024=*/false,
        muzaiten::artwork::Priority::Critical, /*readBytes=*/false,
        [&](muzaiten::artwork::ResolveResult res) {
            ingestOk.store(res.status == muzaiten::artwork::ResolveStatus::Ready && res.tier == 256);
            ingestDone.store(true);
        });
    NT_VERIFY(nt::waitFor([&] { return ingestDone.load(); }, 5000));
    NT_VERIFY(ingestOk.load());

    {
        AdmitArtworkObservation obs;
        obs.recording = rec1;
        if (rel1.starts_with(std::string("release_"))) obs.release = rel1;
        obs.sourceKind = AdmitArtworkObservation::SourceKind::Account;
        obs.service = "ytm";
        obs.artworkKey = "ytm-home-card-ref";
        obs.sha256 = ytmSigned.sha256;
        obs.width = ytmSigned.width;
        obs.height = ytmSigned.height;
        obs.format = ytmSigned.format;
        obs.pdq = ytmSigned.pdq2;
        obs.hasPdq = ytmSigned.hasPdq && ytmSigned.pdqBalanced;
        obs.placeholder = ytmSigned.placeholder;
        obs.palette = ytmSigned.palette;
        obs.at = nowEpochMs();
        ipc->onSignedArtworkObservationReady(std::move(obs));
        ipc->flushSignedArtworkObservationsNow();
        NT_VERIFY(nt::waitFor([&] {
            const auto core = CoreStore::openReusableReader(*fx.corePath);
            if (!core) return false;
            const auto res = core->resolveArtworkForSubject(rec1, rel1, true);
            return res && !res->direct.empty()
                && res->direct.front().sha256Hex == ytmSigned.sha256Hex
                && !res->direct.front().placeholderBytes.empty();
        }, 8000));
    }

    // Set current track to an unhydrated extension track (empty artworkRef) linked to rec1/rel1.
    Track extTrack;
    extTrack.path = "muzaiten-ext:org.muzaiten.ytm/vid-album-track-1";
    extTrack.title = "Album Track 1";
    extTrack.extensionArtworkRef.clear();
    LocalCatalogueIdentity cat;
    cat.recording = rec1;
    cat.canonicalRecording = rec1;
    cat.observedRecording = rec1;
    cat.release = rel1;
    extTrack.localCatalogue = cat;
    coreApp->m_player->resetQueue({extTrack}, 0);
    coreApp->m_player->presentTrack(extTrack);

    // 1. Request source: "current" at tier 512 (now_playing: true) with empty artworkRef.
    //    Core fallback must hit the lower-tier 256 rendition on disk instead of missing.
    const Json curSyncRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("current")},
            {std::string("source"), std::string("current")},
            {std::string("priority"), std::string("critical")},
            {std::string("tier"), 512},
            {std::string("now_playing"), true},
        })})},
    });
    NT_VERIFY(jBool(curSyncRep, std::string("ok")));
    const Json curItem = findSyncResultByKey(curSyncRep, std::string("current"));
    NT_COMPARE(jStr(curItem, std::string("status")), std::string("ready"));
    NT_COMPARE(jInt(curItem, std::string("tier")), 256);
    NT_COMPARE(jStr(curItem, std::string("content_id")), ytmSha);
    NT_VERIFY(!jStr(curItem, std::string("path")).empty());
    NT_VERIFY(nt::fileExists(jStr(curItem, std::string("path"))));
    NT_VERIFY(!jStr(curItem, std::string("placeholder")).empty());
    NT_VERIFY(!jStr(curItem, std::string("palette")).empty());

    // 2. Unhydrated extension tracks with empty artworkRef and no Core/local art must return
    //    transient_missing (never definitive_missing) so backfill can hydrate them later.
    const std::string unhydratedRec = std::string("recording_01NOART00000000000000000000");
    const Json extMissRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            Json::object({
                {std::string("key"), std::string("muzaiten-ext:org.muzaiten.ytm/unhydrated-1")},
                {std::string("source"), std::string("extension")},
                {std::string("extension_id"), std::string("org.muzaiten.ytm")},
                {std::string("artwork_ref"), std::string{}},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
                {std::string("recording_id"), unhydratedRec},
            }),
            Json::object({
                {std::string("key"), std::string("muzaiten-ext:org.muzaiten.ytm/unhydrated-2")},
                {std::string("source"), std::string("local")},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
                {std::string("recording_id"), unhydratedRec},
            }),
        })},
    });
    NT_VERIFY(jBool(extMissRep, std::string("ok")));
    const Json extMiss1 = findSyncResultByKey(extMissRep, std::string("muzaiten-ext:org.muzaiten.ytm/unhydrated-1"));
    NT_COMPARE(jStr(extMiss1, std::string("status")), std::string("transient_missing"));
    const Json extMiss2 = findSyncResultByKey(extMissRep, std::string("muzaiten-ext:org.muzaiten.ytm/unhydrated-2"));
    NT_COMPARE(jStr(extMiss2, std::string("status")), std::string("transient_missing"));

    // 3. When ArtworkStore misses completely, Core still attaches content_id + placeholder on
    //    both pending (local fallback) and transient_missing (release-only / no local fallback).
    NT_VERIFY(jBool(client.request(std::string("artwork-cache-clear")), std::string("ok")));
    const Json coldExtRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            Json::object({
                {std::string("key"), std::string("muzaiten-ext:org.muzaiten.ytm/cold-core-id-pending")},
                {std::string("source"), std::string("extension")},
                {std::string("extension_id"), std::string("org.muzaiten.ytm")},
                {std::string("artwork_ref"), std::string{}},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
                {std::string("recording_id"), rec1},
                {std::string("release_id"), rel1},
            }),
            Json::object({
                {std::string("key"), std::string("muzaiten-ext:org.muzaiten.ytm/cold-core-id-miss")},
                {std::string("source"), std::string("extension")},
                {std::string("extension_id"), std::string("org.muzaiten.ytm")},
                {std::string("artwork_ref"), std::string{}},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
                {std::string("release_id"), rel1},
            }),
        })},
    });
    NT_VERIFY(jBool(coldExtRep, std::string("ok")));
    const Json coldPending = findSyncResultByKey(coldExtRep, std::string("muzaiten-ext:org.muzaiten.ytm/cold-core-id-pending"));
    NT_COMPARE(jStr(coldPending, std::string("status")), std::string("pending"));
    NT_COMPARE(jStr(coldPending, std::string("content_id")), ytmSha);
    NT_VERIFY(!jStr(coldPending, std::string("placeholder")).empty());
    const Json coldMiss = findSyncResultByKey(coldExtRep, std::string("muzaiten-ext:org.muzaiten.ytm/cold-core-id-miss"));
    NT_COMPARE(jStr(coldMiss, std::string("status")), std::string("transient_missing"));
    NT_COMPARE(jStr(coldMiss, std::string("content_id")), ytmSha);
    NT_VERIFY(!jStr(coldMiss, std::string("placeholder")).empty());

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::recommendedTracksSurvivesTailMoveAfterExhaustion()
{
    using namespace muzaiten::domain;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(/*publishSelection=*/true));
    NT_VERIFY(fx.corePath.has_value());

    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {
        {std::string("client_id"), std::string("rec-tail-move")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const Json st = client.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok")) && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object()
            && jInt(st, std::string("pending_fill_count")) == 0;
    }, 15000));

    // Seed queue with [A] and verify recommendations are initially available.
    NT_VERIFY(jBool(client.request(std::string("queue-replace"), {
        {std::string("paths"), Json::array({fx.track1Path})},
    }), std::string("ok")));
    NT_COMPARE(coreApp->m_player->queue().size(), 1);
    NT_VERIFY(coreApp->queueCanGenerate());
    NT_VERIFY(jBool(client.request(std::string("queue")), std::string("queue_can_generate")));

    // Mark A as exhausted tail: queue_can_generate becomes false.
    const std::string occA = std::string(coreApp->m_player->queue().at(0).queueOccurrenceId);
    NT_VERIFY(!occA.empty());
    coreApp->m_exhaustedTail = occA;
    NT_VERIFY(!coreApp->queueCanGenerate());
    NT_VERIFY(!jBool(client.request(std::string("queue")), std::string("queue_can_generate")));

    // Append B -> tail changes, so stale m_exhaustedTail must clear immediately.
    NT_VERIFY(jBool(client.request(std::string("queue-append"), {
        {std::string("paths"), Json::array({fx.track2Path})},
    }), std::string("ok")));
    NT_COMPARE(coreApp->m_player->queue().size(), std::size_t{2});
    NT_VERIFY(coreApp->m_exhaustedTail.empty());
    NT_VERIFY(coreApp->queueCanGenerate());
    NT_VERIFY(jBool(client.request(std::string("queue")), std::string("queue_can_generate")));

    // Move B above A so queue becomes [B, A], re-exposing A as the tail.
    // Because m_exhaustedTail was cleared when B was appended, queue_can_generate must stay true.
    NT_VERIFY(jBool(client.request(std::string("queue-move"), {
        {std::string("rows"), Json::array({1})},
        {std::string("before_start"), true},
    }), std::string("ok")));
    NT_COMPARE(coreApp->m_player->queue().size(), 2);
    NT_COMPARE(coreApp->m_player->queue().at(0).path, fx.track2Path);
    NT_COMPARE(coreApp->m_player->queue().at(1).path, fx.track1Path);
    NT_COMPARE(coreApp->m_player->queue().at(1).queueOccurrenceId, occA);
    NT_VERIFY(coreApp->queueCanGenerate());
    NT_VERIFY(jBool(client.request(std::string("queue")), std::string("queue_can_generate")));

    // Shuffle-mode seed fallback: when the final drawn current row is missing,
    // continuationSeedIndex() must fall back instead of returning the missing row.
    coreApp->m_player->setShuffleMode(ShuffleMode::Queue);
    coreApp->m_player->resetQueue(coreApp->m_player->queue(), 1);
    coreApp->m_player->markTracksMissing({fx.track1Path});
    NT_COMPARE(coreApp->m_player->continuationSeedIndex(), 0);
    // Single-row queue in Shuffle mode has no pending rows: must return -1 when current row is missing.
    coreApp->m_player->resetQueue({coreApp->m_player->queue().at(1)}, 0);
    NT_VERIFY(!coreApp->m_player->shuffleHasPendingRows());
    NT_COMPARE(coreApp->m_player->continuationSeedIndex(), -1);

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::artworkForceCheckStillUsesCoreFallback()
{
    using namespace muzaiten::domain;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(/*publishSelection=*/true));
    NT_VERIFY(fx.corePath.has_value());

    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->m_runtimeIpcV2;
    NT_VERIFY(ipc != nullptr);

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {
        {std::string("client_id"), std::string("force-check-core")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const Json st = client.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok")) && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object()
            && jInt(st, std::string("pending_fill_count")) == 0;
    }, 15000));

    const Json libTracks = client.request(std::string("library-tracks"), {{std::string("limit"), 20}});
    NT_VERIFY(jBool(libTracks, std::string("ok")));
    std::string rec1;
    std::string rel1;
    for (const auto &v : jArr(libTracks, std::string("tracks"))) {
        const Json t = asObj(v);
        if (jStr(t, std::string("path")) == fx.track1Path) {
            rec1 = jStr(t, std::string("recording_id"));
            rel1 = jStr(t, std::string("release_id"));
            break;
        }
    }
    NT_VERIFY(!rec1.empty());

    // Sign and ingest Core-depicted artwork at tier 256.
    const auto rawBytes = makeGradientCoverJpegBytes(256, 256, 37);
    NT_VERIFY(!rawBytes.empty());
    muzaiten::artwork::ArtworkSignerClient signer;
    const auto signedArt = signer.sign(rawBytes);
    NT_VERIFY2(signedArt.ok, signedArt.error.c_str());
    signer.shutdown();
    const std::string artSha = std::string(signedArt.sha256Hex);

    std::atomic_bool ingestDone{false};
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "conn-fc", "fc-ref",
        rawBytes, signedArt.sha256Hex, 256, false,
        muzaiten::artwork::Priority::Critical, false,
        [&](muzaiten::artwork::ResolveResult) { ingestDone.store(true); });
    NT_VERIFY(nt::waitFor([&] { return ingestDone.load(); }, 5000));

    AdmitArtworkObservation obs;
    obs.recording = rec1;
    if (rel1.starts_with(std::string("release_"))) obs.release = rel1;
    obs.sourceKind = AdmitArtworkObservation::SourceKind::Account;
    obs.service = "ytm";
    obs.artworkKey = "fc-ref";
    obs.sha256 = signedArt.sha256;
    obs.width = signedArt.width;
    obs.height = signedArt.height;
    obs.format = signedArt.format;
    obs.pdq = signedArt.pdq2;
    obs.hasPdq = signedArt.hasPdq && signedArt.pdqBalanced;
    obs.placeholder = signedArt.placeholder;
    obs.palette = signedArt.palette;
    obs.at = nowEpochMs();
    ipc->onSignedArtworkObservationReady(std::move(obs));
    ipc->flushSignedArtworkObservationsNow();
    NT_VERIFY(nt::waitFor([&] {
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto res = core->resolveArtworkForSubject(rec1, rel1, true);
        return res && !res->direct.empty() && res->direct.front().sha256Hex == signedArt.sha256Hex;
    }, 8000));

    // Poison local negative cache for track1 (no local cover exists), and test force_check=true on:
    // 1) core:<rec1> key
    // 2) ref-less muzaiten-ext: key
    // 3) local track without local art (must clear negative cache, attempt decode, then fall back to Core!)
    const std::string coreKey = std::string("core:") + rec1;
    const std::string extKey = std::string("muzaiten-ext:org.muzaiten.ytm/refless-fc");
    const std::string localKey = std::string("local-fc-key");
    const std::string localDir = std::filesystem::path(fx.track1Path).parent_path().string();
    ipc->rememberLocalArtworkMiss((localDir + '|' + fx.track1Path + '|' + std::string("256")));

    const Json rep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 200},
        {std::string("items"), Json::array({
            Json::object({
                {std::string("key"), coreKey},
                {std::string("source"), std::string("core")},
                {std::string("priority"), std::string("critical")},
                {std::string("tier"), 256},
                {std::string("force_check"), true},
                {std::string("recording_id"), rec1},
                {std::string("release_id"), rel1},
            }),
            Json::object({
                {std::string("key"), extKey},
                {std::string("source"), std::string("extension")},
                {std::string("extension_id"), std::string("org.muzaiten.ytm")},
                {std::string("artwork_ref"), std::string{}},
                {std::string("priority"), std::string("critical")},
                {std::string("tier"), 256},
                {std::string("force_check"), true},
                {std::string("recording_id"), rec1},
                {std::string("release_id"), rel1},
            }),
            Json::object({
                {std::string("key"), localKey},
                {std::string("source"), std::string("local")},
                {std::string("file_path"), fx.track1Path},
                {std::string("directory"), localDir},
                {std::string("priority"), std::string("critical")},
                {std::string("tier"), 256},
                {std::string("force_check"), true},
                {std::string("recording_id"), rec1},
                {std::string("release_id"), rel1},
            }),
        })},
    });
    NT_VERIFY(jBool(rep, std::string("ok")));

    const Json coreRes = findSyncResultByKey(rep, coreKey);
    NT_COMPARE(jStr(coreRes, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(coreRes, std::string("content_id")), artSha);

    const Json extRes = findSyncResultByKey(rep, extKey);
    NT_COMPARE(jStr(extRes, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(extRes, std::string("content_id")), artSha);

    // Local track with force_check=true decodes async, misses local art, and falls back to Core -> artwork-ready push!
    Json localReady = Json::object();
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const auto &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            if (jStr(it, std::string("key")) == localKey) {
                localReady = it;
                return true;
            }
        }
        return false;
    }, 5000));
    NT_COMPARE(jStr(localReady, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(localReady, std::string("content_id")), artSha);

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::artworkMetaCacheProjectionAndPinIsolation()
{
    using namespace muzaiten::domain;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(/*publishSelection=*/true));
    NT_VERIFY(fx.corePath.has_value());

    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->m_runtimeIpcV2;
    NT_VERIFY(ipc != nullptr);

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {
        {std::string("client_id"), std::string("meta-cache-pin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    const std::string pubUri = std::string("muzaiten-ext:org.muzaiten.ytm/pub-song-1");
    const std::string privUri = std::string("muzaiten-ext:org.muzaiten.ytm/priv-song-1");

    // Seed two distinct JPEGs into ArtworkStore: one for pub-ref (empty connectionId), one for priv-a-ref (acct-A).
    const auto pubBytes = makeGradientCoverJpegBytes(128, 128, 11);
    const auto privBytes = makeGradientCoverJpegBytes(128, 128, 77);
    NT_VERIFY(!pubBytes.empty());
    NT_VERIFY(!privBytes.empty());
    const std::string pubSha = std::string(
        nt::sha256Hex(std::span<const std::uint8_t>(pubBytes)));
    const std::string privSha = std::string(
        nt::sha256Hex(std::span<const std::uint8_t>(privBytes)));

    std::atomic_int ingestsDone{0};
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "", "pub-ref", pubBytes, pubSha, 256, false,
        muzaiten::artwork::Priority::Critical, false,
        [&](muzaiten::artwork::ResolveResult) { ingestsDone.fetch_add(1); });
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "acct-A", "priv-a-ref", privBytes, privSha, 256, false,
        muzaiten::artwork::Priority::Critical, false,
        [&](muzaiten::artwork::ResolveResult) { ingestsDone.fetch_add(1); });
    NT_VERIFY(nt::waitFor([&] { return ingestsDone.load() == 2; }, 5000));

    // Seed m_extensionTrackMetaCache directly:
    // - public entry for pubUri -> pub-ref
    // - account-A pinned entry for privUri -> priv-a-ref
    AppCore::CachedExtensionTrackMeta pubMeta;
    pubMeta.artworkRef = "pub-ref";
    pubMeta.artworkSha256 = pubSha;
    pubMeta.listingId = "listing_pub_01";
    coreApp->m_extensionTrackMetaCache.insert_or_assign(
        "ext-owner|0|org.muzaiten.ytm||" + pubUri, pubMeta);

    AppCore::CachedExtensionTrackMeta privMeta;
    privMeta.artworkRef = "priv-a-ref";
    privMeta.artworkSha256 = privSha;
    privMeta.listingId = "listing_priv_a_01";
    coreApp->m_extensionTrackMetaCache.insert_or_assign(
        "ext-owner|1|org.muzaiten.ytm|acct-A|" + privUri, privMeta);

    // 1. Verify strict public->any pin isolation in lookupCachedExtensionArtwork.
    bool blocked = false;
    const auto hPubToPub = coreApp->lookupCachedExtensionArtwork(pubUri, {}, &blocked);
    NT_VERIFY(hPubToPub.has_value());
    NT_COMPARE(hPubToPub->artworkRef, std::string("pub-ref"));
    NT_VERIFY(hPubToPub->isPublic);
    NT_VERIFY(!blocked);

    const auto hPubToAcctB = coreApp->lookupCachedExtensionArtwork(pubUri, "acct-B", &blocked);
    NT_VERIFY(hPubToAcctB.has_value());
    NT_COMPARE(hPubToAcctB->artworkRef, std::string("pub-ref"));
    NT_VERIFY(hPubToAcctB->isPublic);
    NT_VERIFY(hPubToAcctB->connectionId.empty());

    const auto hPrivToAcctA = coreApp->lookupCachedExtensionArtwork(privUri, "acct-A", &blocked);
    NT_VERIFY(hPrivToAcctA.has_value());
    NT_COMPARE(hPrivToAcctA->artworkRef, std::string("priv-a-ref"));
    NT_VERIFY(!hPrivToAcctA->isPublic);

    const auto hPrivToPub = coreApp->lookupCachedExtensionArtwork(privUri, {}, &blocked);
    NT_VERIFY(!hPrivToPub.has_value());
    NT_VERIFY(blocked);

    blocked = false;
    const auto hPrivToAcctB = coreApp->lookupCachedExtensionArtwork(privUri, "acct-B", &blocked);
    NT_VERIFY(!hPrivToAcctB.has_value());
    NT_VERIFY(blocked);

    // 2. Verify projection-time extension_artwork_ref & listing_id fill on `queue` IPC JSON.
    Track t0; t0.path = pubUri; t0.title = "Pub Row";
    Track t1; t1.path = pubUri; t1.title = "AcctB Sees Pub"; t1.extensionConnectionId = "acct-B";
    Track t2; t2.path = privUri; t2.title = "AcctA Sees PrivA"; t2.extensionConnectionId = "acct-A";
    Track t3; t3.path = privUri; t3.title = "Pub Must Not See PrivA";
    Track t4; t4.path = privUri; t4.title = "AcctB Must Not See PrivA"; t4.extensionConnectionId = "acct-B";
    coreApp->m_player->resetQueue({t0, t1, t2, t3, t4}, 0);

    const Json qRep = client.request(std::string("queue"));
    NT_VERIFY(jBool(qRep, std::string("ok")));
    const Json qTracks = jArr(qRep, std::string("tracks"));
    NT_COMPARE(qTracks.size(), 5);

    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("extension_artwork_ref")), std::string("pub-ref"));
    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("listing_id")), std::string("listing_pub_01"));
    NT_VERIFY(!jStr(asObj(qTracks.at(0)), std::string("artwork_key")).empty());

    NT_COMPARE(jStr(asObj(qTracks.at(1)), std::string("extension_artwork_ref")), std::string("pub-ref"));
    NT_COMPARE(jStr(asObj(qTracks.at(2)), std::string("extension_artwork_ref")), std::string("priv-a-ref"));
    NT_VERIFY(jStr(asObj(qTracks.at(3)), std::string("extension_artwork_ref")).empty());
    NT_VERIFY(jStr(asObj(qTracks.at(4)), std::string("extension_artwork_ref")).empty());

    // 3. Verify handleArtworkSync resolves ref-less muzaiten-ext: rows via m_extensionTrackMetaCache -> ArtworkStore
    //    AND refuses to leak acct-A's private art to public or acct-B!
    const Json syncRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            Json::object({
                {std::string("key"), pubUri},
                {std::string("source"), std::string("local")},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
            }),
            Json::object({
                {std::string("key"), std::string("key-pub-acctB")},
                {std::string("media_uri"), pubUri},
                {std::string("source"), std::string("extension")},
                {std::string("extension_id"), std::string("org.muzaiten.ytm")},
                {std::string("connection_id"), std::string("acct-B")},
                {std::string("artwork_ref"), std::string{}},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
            }),
            Json::object({
                {std::string("key"), std::string("key-priv-acctA")},
                {std::string("media_uri"), privUri},
                {std::string("source"), std::string("extension")},
                {std::string("extension_id"), std::string("org.muzaiten.ytm")},
                {std::string("connection_id"), std::string("acct-A")},
                {std::string("artwork_ref"), std::string{}},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
            }),
            Json::object({
                {std::string("key"), std::string("key-priv-acctB")},
                {std::string("media_uri"), privUri},
                {std::string("source"), std::string("extension")},
                {std::string("extension_id"), std::string("org.muzaiten.ytm")},
                {std::string("connection_id"), std::string("acct-B")},
                {std::string("artwork_ref"), std::string{}},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
            }),
            Json::object({
                {std::string("key"), privUri},
                {std::string("source"), std::string("local")},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
            }),
        })},
    });
    NT_VERIFY(jBool(syncRep, std::string("ok")));

    NT_COMPARE(jStr(findSyncResultByKey(syncRep, pubUri), std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(findSyncResultByKey(syncRep, pubUri), std::string("content_id")), pubSha);
    NT_COMPARE(jStr(findSyncResultByKey(syncRep, std::string("key-pub-acctB")), std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(findSyncResultByKey(syncRep, std::string("key-pub-acctB")), std::string("content_id")), pubSha);
    NT_COMPARE(jStr(findSyncResultByKey(syncRep, std::string("key-priv-acctA")), std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(findSyncResultByKey(syncRep, std::string("key-priv-acctA")), std::string("content_id")), privSha);
    NT_COMPARE(jStr(findSyncResultByKey(syncRep, std::string("key-priv-acctB")), std::string("status")), std::string("transient_missing"));
    NT_COMPARE(jStr(findSyncResultByKey(syncRep, privUri), std::string("status")), std::string("transient_missing"));

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::batchedDetailHydrationPatchesLiveQueueAndEmitsListingId()
{
    using namespace muzaiten::domain;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(/*publishSelection=*/true));
    NT_VERIFY(fx.corePath.has_value());

    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {
        {std::string("client_id"), std::string("batch-detail-patch")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    NT_TRY_VERIFY_WITH_TIMEOUT(coreApp->serviceRouting() && coreApp->serviceRouting()->observationOwnersReady(), 5000);

    const std::string uri1 = std::string("muzaiten-ext:org.muzaiten.ytm/detail-track-1");
    const std::string uri2 = std::string("muzaiten-ext:org.muzaiten.ytm/detail-track-2");
    const std::string uriPriv = std::string("muzaiten-ext:org.muzaiten.ytm/detail-priv-3");

    // Seed live queue with ref-less tracks:
    // row 0: public uri1
    // row 1: account-pinned (acct-A) uri2
    // row 2: account-pinned (acct-B) uriPriv (must NOT be patched by acct-A update!)
    Track q0;
    q0.path = uri1;
    q0.title = "Track One";
    q0.extensionListing = TrackListingIdentity{"ytm", "detail-track-1", {}, {}, {}, false};
    Track q1;
    q1.path = uri2;
    q1.title = "Track Two";
    q1.extensionConnectionId = "acct-A";
    Track q2;
    q2.path = uriPriv;
    q2.title = "Track Three";
    q2.extensionConnectionId = "acct-B";
    coreApp->m_player->resetQueue({q0, q1, q2}, 0);

    int queueChangedEmissions = 0;
    std::vector<int> lastChangedRows;
    auto queueTracksConn = coreApp->m_player->queueTracksChanged.connectScoped(
        [&](const std::vector<int> &rows) {
            ++queueChangedEmissions;
            lastChangedRows = std::vector<int>(rows.begin(), rows.end());
        });

    // Build a batched Detail page with artworkRef + listingId for all three.
    Track d0 = q0;
    d0.extensionArtworkRef = "detail-art-1";
    d0.extensionListingId = "listing_detail_01";

    Track d1;
    d1.path = uri2;
    d1.title = "Track Two";
    d1.extensionListing = TrackListingIdentity{"ytm", "detail-track-2", {}, {}, {}, false};
    d1.extensionArtworkRef = "detail-pub-art-2";
    d1.extensionListingId = "listing_detail_02";

    Track dPriv;
    dPriv.path = uriPriv;
    dPriv.title = "Track Three";
    dPriv.extensionConnectionId = "acct-A";
    dPriv.extensionArtworkRef = "detail-priv-a-art-3";
    dPriv.extensionListingId = "listing_priv_a_03";

    coreApp->rememberExtensionTrackMetadata(std::vector<Track>{d0, d1, dPriv}, nullptr, /*patchLiveQueue=*/true);

    // Must emit at most ONE queueTracksChanged delta for the entire batch!
    NT_COMPARE(queueChangedEmissions, 1);
    NT_COMPARE(lastChangedRows, (std::vector<int>{0, 1}));

    // Verify live queue tracks were patched in memory respecting public->any pin isolation!
    NT_COMPARE(coreApp->m_player->queue().at(0).extensionArtworkRef, std::string("detail-art-1"));
    NT_COMPARE(coreApp->m_player->queue().at(0).extensionListingId, std::string("listing_detail_01"));
    NT_COMPARE(coreApp->m_player->queue().at(1).extensionArtworkRef, std::string("detail-pub-art-2"));
    NT_VERIFY(coreApp->m_player->queue().at(2).extensionArtworkRef.empty());

    // Verify `queue` IPC reply emits `listing_id` and `extension_artwork_ref`.
    const Json qRep = client.request(std::string("queue"));
    NT_VERIFY(jBool(qRep, std::string("ok")));
    const Json qTracks = jArr(qRep, std::string("tracks"));
    NT_COMPARE(qTracks.size(), 3);
    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("listing_id")), std::string("listing_detail_01"));
    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("extension_artwork_ref")), std::string("detail-art-1"));
    NT_COMPARE(jStr(asObj(qTracks.at(1)), std::string("extension_artwork_ref")), std::string("detail-pub-art-2"));
    NT_VERIFY(jStr(asObj(qTracks.at(2)), std::string("extension_artwork_ref")).empty());

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::debugTelemetryExplainAndJsonlPrivacy()
{
    using namespace muzaiten::domain;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(/*publishSelection=*/true));
    NT_VERIFY(fx.corePath.has_value());

    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto priorTel = getEnvVal("MUZAITEN_DEBUG_TELEMETRY");
    const auto restoreEnv = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
        if (priorTel.isNull()) ::unsetenv("MUZAITEN_DEBUG_TELEMETRY");
        else setEnvStr("MUZAITEN_DEBUG_TELEMETRY", priorTel);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");
    ::unsetenv("MUZAITEN_DEBUG_TELEMETRY");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->m_runtimeIpcV2;
    NT_VERIFY(ipc != nullptr);

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    const Json helloRep = client.request(std::string("hello"), {
        {std::string("client_id"), std::string("telemetry-test")},
        {std::string("access_tier"), std::string("admin")},
    });
    NT_VERIFY(jBool(helloRep, std::string("ok")));
    const std::string sessionId = jStr(helloRep, std::string("telemetry_session_id"));
    NT_VERIFY(sessionId.size() >= 16);
    NT_COMPARE(jBool(helloRep, std::string("debug_telemetry"), true), false);

    NT_VERIFY(jBool(client.request(std::string("subscribe")), std::string("ok")));

    // 1. Disabled by default: zero writes, trace file does not exist.
    const Json stOff = client.request(std::string("debug-telemetry-status"));
    NT_VERIFY(jBool(stOff, std::string("ok")));
    NT_COMPARE(jBool(stOff, std::string("enabled"), true), false);
    NT_COMPARE(jStr(stOff, std::string("session_id")), sessionId);
    NT_COMPARE(jInt64(stOff, std::string("events_written"), -1), 0);
    const std::string defaultTracePath = jStr(stOff, std::string("trace_path"));
    NT_VERIFY(!defaultTracePath.empty());
    NT_VERIFY(!nt::fileExists(defaultTracePath));

    // Seed ArtworkStore with one direct ext alias and one meta-cache ext alias.
    const auto raw = makeGradientCoverJpegBytes(128, 128, 53);
    NT_VERIFY(!raw.empty());
    const std::string sha = std::string(
        nt::sha256Hex(std::span<const std::uint8_t>(raw)));

    std::atomic_int ingests{0};
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "", "direct-ref", raw, sha, 256, false,
        muzaiten::artwork::Priority::Critical, false,
        [&](muzaiten::artwork::ResolveResult) { ingests.fetch_add(1); });
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "", "cached-ref", raw, sha, 256, false,
        muzaiten::artwork::Priority::Critical, false,
        [&](muzaiten::artwork::ResolveResult) { ingests.fetch_add(1); });
    NT_VERIFY(nt::waitFor([&] { return ingests.load() == 2; }, 5000));

    const std::string cachedUri = std::string("muzaiten-ext:org.muzaiten.ytm/cached-row");
    const std::string pinBlockedUri = std::string("muzaiten-ext:org.muzaiten.ytm/pin-blocked-row");
    AppCore::CachedExtensionTrackMeta mCached;
    mCached.artworkRef = "cached-ref";
    mCached.artworkSha256 = sha;
    coreApp->m_extensionTrackMetaCache.insert_or_assign("ext-owner|0|org.muzaiten.ytm||" + cachedUri, mCached);
    AppCore::CachedExtensionTrackMeta mPriv;
    mPriv.artworkRef = "secret-ref";
    coreApp->m_extensionTrackMetaCache.insert_or_assign("ext-owner|1|org.muzaiten.ytm|acct-secret|" + pinBlockedUri, mPriv);

    // Populate queue with 6 distinct diagnostic scenarios.
    Track r0; r0.path = "muzaiten-ext:org.muzaiten.ytm/direct-row"; r0.title = "Direct Ready";
    r0.extensionArtworkRef = "direct-ref"; r0.extensionArtworkSha256 = sha;
    Track r1; r1.path = cachedUri; r1.title = "Meta Cache Ready";
    Track r2; r2.path = pinBlockedUri; r2.title = "Pin Blocked";
    Track r3; r3.path = "muzaiten-ext:org.muzaiten.ytm/no-ref-row"; r3.title = "No Ref No Cache";
    Track r4; r4.path = "/nonexistent/path/missing-file.flac"; r4.title = "Missing Local";
    {
        LocalFileIdentity lf;
        lf.id = "file_missing_01";
        lf.placementVersion = 1;
        lf.adHoc = false;
        r4.localFile = lf;
    }
    Track r5; r5.path = "muzaiten-ext:org.muzaiten.ytm/frozen-row"; r5.title = "Client Frozen";
    coreApp->m_player->resetQueue({r0, r1, r2, r3, r4, r5}, 0);

    // Push client-reported state marking row 5 as retry_frozen.
    const Json cStateRep = client.request(std::string("debug-telemetry-client-state"), {
        {std::string("view"), std::string("queue")},
        {std::string("reporting"), true},
        {std::string("rows"), Json::array({Json::object({
            {std::string("index"), 5},
            {std::string("media_uri"), std::string(r5.path)},
            {std::string("client_status"), std::string("missing")},
            {std::string("client_fallback_kind"), std::string("retry_frozen")},
            {std::string("retry_frozen"), true},
        })})},
    });
    NT_VERIFY(jBool(cStateRep, std::string("ok")));
    NT_COMPARE(jInt(cStateRep, std::string("umber_clients_reporting")), 1);

    // Snapshot mutable caches before explain to prove strict side-effect-freedom.
    const auto syncClientsBefore = ipc->m_artworkSyncClients.size();
    const auto localMissBefore = ipc->m_localArtworkMisses.size();
    const auto extMissBefore = ipc->m_extensionArtworkMisses.size();

    const Json explainRep = client.request(std::string("debug-telemetry-explain-artwork"), {
        {std::string("view"), std::string("queue")},
    });
    NT_VERIFY(jBool(explainRep, std::string("ok")));
    NT_COMPARE(ipc->m_artworkSyncClients.size(), syncClientsBefore);
    NT_COMPARE(ipc->m_localArtworkMisses.size(), localMissBefore);
    NT_COMPARE(ipc->m_extensionArtworkMisses.size(), extMissBefore);
    NT_COMPARE(jInt(explainRep, std::string("total_inspected")), 6);
    NT_COMPARE(jInt(explainRep, std::string("ready_count")), 2);
    NT_COMPARE(jInt(explainRep, std::string("fallback_count")), 4);

    const Json rows = jArr(explainRep, std::string("rows"));
    NT_COMPARE(rows.size(), 6);
    for (const auto &v : rows) {
        const std::string rc = jStr(asObj(v), std::string("reason_code"));
        NT_VERIFY(!rc.empty());
        NT_VERIFY(rc != std::string("unexplained"));
    }
    NT_COMPARE(jStr(asObj(rows.at(0)), std::string("verdict")), std::string("ready"));
    NT_COMPARE(jStr(asObj(rows.at(0)), std::string("reason_code")), std::string("ready_direct_ext_alias"));
    NT_COMPARE(jStr(asObj(rows.at(1)), std::string("verdict")), std::string("ready"));
    NT_COMPARE(jStr(asObj(rows.at(1)), std::string("reason_code")), std::string("ready_via_meta_cache_alias"));
    NT_COMPARE(jBool(asObj(rows.at(1)), std::string("meta_cache_hit")), true);
    NT_COMPARE(jStr(asObj(rows.at(2)), std::string("verdict")), std::string("fallback"));
    NT_COMPARE(jStr(asObj(rows.at(2)), std::string("reason_code")), std::string("miss_meta_cache_pin_mismatch"));
    NT_COMPARE(jBool(asObj(rows.at(2)), std::string("meta_cache_blocked_by_pin")), true);
    NT_COMPARE(jStr(asObj(rows.at(3)), std::string("reason_code")), std::string("miss_empty_ext_ref_and_no_cache"));
    NT_COMPARE(jStr(asObj(rows.at(4)), std::string("reason_code")), std::string("miss_local_file_missing"));
    NT_COMPARE(jStr(asObj(rows.at(5)), std::string("reason_code")), std::string("miss_client_retry_frozen"));

    // only_missing filter returns only the 4 non-ready rows.
    const Json onlyMissRep = client.request(std::string("debug-telemetry-explain-artwork"), {
        {std::string("view"), std::string("queue")},
        {std::string("only_missing"), true},
    });
    NT_VERIFY(jBool(onlyMissRep, std::string("ok")));
    NT_COMPARE(jArr(onlyMissRep, std::string("rows")).size(), 4);

    // 2. Toggle Tier A telemetry ON live -> verify broadcast delta -> emit events -> toggle OFF -> verify JSONL privacy.
    const Json setOn = client.request(std::string("debug-telemetry-set"), {
        {std::string("enabled"), true},
    });
    NT_VERIFY(jBool(setOn, std::string("ok")));
    NT_COMPARE(jBool(setOn, std::string("enabled")), true);

    bool sawTelemetryDelta = false;
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("domain")) == std::string("telemetry") && jBool(ev, std::string("enabled"))) {
            sawTelemetryDelta = true;
            return true;
        }
        return false;
    }, 3000));
    NT_VERIFY(sawTelemetryDelta);

    const std::string secretConn = std::string("secret-account-token-xyz");
    NT_VERIFY(jBool(client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            Json::object({
                {std::string("key"), std::string("key-direct-telemetry")},
                {std::string("source"), std::string("extension")},
                {std::string("extension_id"), std::string("org.muzaiten.ytm")},
                {std::string("connection_id"), secretConn},
                {std::string("artwork_ref"), std::string("direct-ref")},
                {std::string("artwork_sha256"), sha},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
            }),
        })},
    }), std::string("ok")));

    const Json setOff = client.request(std::string("debug-telemetry-set"), {
        {std::string("enabled"), false},
    });
    NT_VERIFY(jBool(setOff, std::string("ok")));
    NT_COMPARE(jBool(setOff, std::string("enabled"), true), false);
    NT_VERIFY(jInt64(setOff, std::string("events_written")) >= 1);

    LocalFile traceFile(defaultTracePath);
    NT_VERIFY2(traceFile.open(OpenReadOnly | OpenText), std::string(defaultTracePath).c_str());
    const std::string contents = traceFile.readAll();
    NT_VERIFY(!contents.empty());
    NT_VERIFY2(!contents.contains(secretConn), "Raw connection_id leaked into telemetry JSONL!");

    const std::vector<std::string> lines = splitChar(contents, '\n');
    int parsedCount = 0;
    bool sawHashedConn = false;
    for (const std::string &line : lines) {
        if (trimCopy(line).empty()) continue;
        const auto parsedDoc = muzaiten::native::parseJson(line);
        NT_VERIFY2(parsedDoc.has_value(), parsedDoc.has_value() ? "" : parsedDoc.error().c_str());
        const Json &doc = *parsedDoc;
        NT_VERIFY(doc.is_object());
        const Json obj = asObj(doc);
        NT_COMPARE(jStr(obj, std::string("proc")), std::string("runtime"));
        NT_COMPARE(jStr(obj, std::string("session_id")), sessionId);
        NT_VERIFY(jInt64(obj, std::string("ts_mono_us")) > 0);
        NT_VERIFY(jInt64(obj, std::string("ts_wall_ms")) > 0);
        const std::string acctHash = jStr(jObj(obj, std::string("fields")), std::string("account_hash"));
        if (acctHash.starts_with(std::string("conn_")) && acctHash.size() == 17) {
            sawHashedConn = true;
        }
        ++parsedCount;
    }
    NT_VERIFY(parsedCount >= 1);
    NT_VERIFY(sawHashedConn);

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::artworkAvgRgbOmitWhenUnknownAndTelemetryExplainDefaults()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    fx.selectEndpoint();

    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto restoreEnv = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));

    // Create a genuine pure-black (0x000000) cover image in a dedicated folder.
    const std::string blackDir = joinPath(fx.tempDir.path(), std::string("black-cover-album"));
    NT_VERIFY(mkpath(blackDir));
    const std::string blackCoverPath = joinPath(blackDir, std::string("cover.png"));
    NT_VERIFY(writeSolidPng(blackCoverPath, 160, 160, 0, 0, 0));

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr && coreApp->m_runtimeIpcV2 != nullptr);
    RuntimeIpcV2 *ipc = coreApp->m_runtimeIpcV2;

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {
        {std::string("client_id"), std::string("avg-rgb-test")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    // 1. artwork-resolve misses must OMIT "avg_rgb" (never emit 0).
    const Json defMiss = client.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("local")},
        {std::string("directory"), fx.album2Dir},
        {std::string("size"), 256},
    });
    NT_VERIFY(jBool(defMiss, std::string("ok")));
    NT_COMPARE(jStr(defMiss, std::string("status")), std::string("definitive_missing"));
    NT_VERIFY2(!defMiss.contains(std::string("avg_rgb")), "definitive_missing reply must omit avg_rgb");

    const Json transMiss = client.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("extension_id"), std::string("org.example.unavailable")},
        {std::string("artwork_ref"), std::string("ref-unavail")},
        {std::string("size"), 256},
    });
    NT_VERIFY(jBool(transMiss, std::string("ok")));
    NT_COMPARE(jStr(transMiss, std::string("status")), std::string("transient_missing"));
    NT_VERIFY2(!transMiss.contains(std::string("avg_rgb")), "transient_missing reply must omit avg_rgb");

    // 2. artwork-sync misses must OMIT "avg_rgb".
    const Json syncMissRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            Json::object({
                {std::string("key"), std::string("missing-local-key")},
                {std::string("source"), std::string("local")},
                {std::string("directory"), fx.album2Dir},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
            }),
            Json::object({
                {std::string("key"), std::string("muzaiten-ext:org.muzaiten.ytm/missing-ext-row")},
                {std::string("source"), std::string("extension")},
                {std::string("extension_id"), std::string("org.muzaiten.ytm")},
                {std::string("artwork_ref"), std::string{}},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
            }),
        })},
    });
    NT_VERIFY(jBool(syncMissRep, std::string("ok")));
    const Json syncLocalDef = findSyncResultByKey(syncMissRep, std::string("missing-local-key"));
    NT_COMPARE(jStr(syncLocalDef, std::string("status")), std::string("definitive_missing"));
    NT_VERIFY(!syncLocalDef.contains(std::string("avg_rgb")));
    const Json syncExtTrans = findSyncResultByKey(syncMissRep, std::string("muzaiten-ext:org.muzaiten.ytm/missing-ext-row"));
    NT_COMPARE(jStr(syncExtTrans, std::string("status")), std::string("transient_missing"));
    NT_VERIFY(!syncExtTrans.contains(std::string("avg_rgb")));

    // 3. Genuine pure-black (0x000000) cover MUST still emit "avg_rgb": 0 on both resolve and warm sync!
    const Json blackRep = client.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("local")},
        {std::string("directory"), blackDir},
        {std::string("size"), 128},
    });
    NT_VERIFY(jBool(blackRep, std::string("ok")));
    NT_COMPARE(jStr(blackRep, std::string("status")), std::string("ready"));
    NT_VERIFY(blackRep.contains(std::string("avg_rgb")));
    NT_COMPARE(jInt64(blackRep, std::string("avg_rgb"), -1), 0);

    const Json blackSync = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("black-cover-key")},
            {std::string("source"), std::string("local")},
            {std::string("directory"), blackDir},
            {std::string("priority"), std::string("viewport")},
            {std::string("tier"), 128},
        })})},
    });
    NT_VERIFY(jBool(blackSync, std::string("ok")));
    const Json blackSyncItem = findSyncResultByKey(blackSync, std::string("black-cover-key"));
    NT_COMPARE(jStr(blackSyncItem, std::string("status")), std::string("ready"));
    NT_VERIFY(blackSyncItem.contains(std::string("avg_rgb")));
    NT_COMPARE(jInt64(blackSyncItem, std::string("avg_rgb"), -1), 0);

    // 4. debug-telemetry-explain-artwork defaults: queue -> 64, current -> 512, library -> 256;
    //    reports highest_disk_tier, ext_subject_hit, ext_subject_tier, ext_subject_uri, ext_artwork_provisional.
    const auto raw = makeGradientCoverJpegBytes(256, 256, 77);
    const std::string rawSha = std::string(
        nt::sha256Hex(std::span<const std::uint8_t>(raw)));
    const std::string subjUri = std::string("muzaiten-ext:org.muzaiten.ytm/vid-explain-1");
    std::atomic_bool ingested{false};
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "", "prov-ref-explain", raw, rawSha, 256, false,
        muzaiten::artwork::Priority::Critical, false,
        [&](muzaiten::artwork::ResolveResult) { ingested.store(true); },
        subjUri, /*subjectProvisional=*/true, /*subjectConnectionId=*/"");
    NT_VERIFY(nt::waitFor([&] { return ingested.load(); }, 5000));

    Track curTrack;
    curTrack.path = subjUri;
    curTrack.title = "Explain Subject Track";
    curTrack.extensionArtworkRef = "rotated-unseen-ref";
    curTrack.extensionArtworkProvisional = true;
    coreApp->m_player->resetQueue({curTrack}, 0);
    coreApp->m_player->presentTrack(curTrack);

    const Json explainQueue = client.request(std::string("debug-telemetry-explain-artwork"), {
        {std::string("view"), std::string("queue")},
    });
    NT_VERIFY(jBool(explainQueue, std::string("ok")));
    NT_COMPARE(jInt(explainQueue, std::string("requested_tier")), 64);
    const Json qRow = asObj(jArr(explainQueue, std::string("rows")).at(0));
    NT_COMPARE(jInt(qRow, std::string("requested_tier")), 64);
    NT_COMPARE(jStr(qRow, std::string("verdict")), std::string("ready"));
    NT_COMPARE(jStr(qRow, std::string("reason_code")), std::string("ready_ext_subject_alias"));
    NT_COMPARE(jBool(qRow, std::string("ext_subject_hit")), true);
    NT_COMPARE(jInt(qRow, std::string("ext_subject_tier")), 64);
    NT_COMPARE(jInt(qRow, std::string("highest_disk_tier")), 256);
    NT_COMPARE(jStr(qRow, std::string("ext_subject_uri")), subjUri);
    NT_COMPARE(jBool(qRow, std::string("ext_artwork_provisional")), true);

    const Json explainCurrent = client.request(std::string("debug-telemetry-explain-artwork"), {
        {std::string("view"), std::string("current")},
    });
    NT_VERIFY(jBool(explainCurrent, std::string("ok")));
    NT_COMPARE(jInt(explainCurrent, std::string("requested_tier")), 512);
    const Json cRow = asObj(jArr(explainCurrent, std::string("rows")).at(0));
    NT_COMPARE(jInt(cRow, std::string("requested_tier")), 512);
    NT_COMPARE(jBool(cRow, std::string("ext_subject_hit")), true);
    NT_COMPARE(jInt(cRow, std::string("ext_subject_tier")), 256);
    NT_COMPARE(jInt(cRow, std::string("highest_disk_tier")), 256);
    NT_COMPARE(jStr(cRow, std::string("ext_subject_uri")), subjUri);
    NT_COMPARE(jBool(cRow, std::string("ext_artwork_provisional")), true);

    const Json explainLib = client.request(std::string("debug-telemetry-explain-artwork"), {
        {std::string("view"), std::string("library")},
        {std::string("rows"), Json::array({Json::object({
            {std::string("media_uri"), subjUri},
            {std::string("source"), std::string("extension")},
        })})},
    });
    NT_VERIFY(jBool(explainLib, std::string("ok")));
    NT_COMPARE(jInt(explainLib, std::string("requested_tier")), 256);

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::extensionArtworkItemFetchSelfHealCatalogueSubjectAndCacheClear_data()
{
    for (const char *mode : {"cold", "warm", "resident", "binding", "unavailable", "provisional", "schedule", "conflict"})
    nt::addRow(mode, std::string(mode));
}

void RuntimeIpcV2Test::extensionArtworkItemFetchSelfHealCatalogueSubjectAndCacheClear()
{
    const auto mode = nt::fetch<std::string>();
    const bool conflict = mode == std::string("conflict");
    const bool schedule = mode == std::string("schedule") || conflict;
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;

    const std::string python = findExecStr(std::string("python3"));
    if (python.empty()) NT_SKIP("python3 is not available");

    RuntimeFixture fx;
    NT_VERIFY2(fx.seedCore(/*publishSelection=*/true), "Failed to seed Core profile");
    NT_VERIFY(fx.corePath.has_value());
    fx.selectEndpoint();

    const std::string extId = std::string("org.example.selfhealart");
    const std::string extDir = joinPath(fx.stateRoot, std::string("data/extensions"));
    const std::string manifestDir = extDir;
    NT_VERIFY(mkpath(extDir));

    const auto jpg256Vec = makeGradientCoverJpegBytes(256, 256, 88);
    NT_VERIFY(!jpg256Vec.empty());
    const std::string jpg256Bytes(reinterpret_cast<const char *>(jpg256Vec.data()),
                                 static_cast<std::size_t>(jpg256Vec.size()));
    const std::string jpg256Sha = std::string(
        nt::sha256Hex(jpg256Bytes));
    const std::string jpg256Path = joinPath(fx.tempDir.path(), std::string("fixture-selfheal-256.jpg"));
    {
        LocalFile f(jpg256Path);
        NT_VERIFY(f.open(OpenWriteOnly | OpenTruncate));
        NT_COMPARE(f.write(jpg256Bytes), jpg256Bytes.size());
    }

    if (schedule) {
        LocalFile flag(joinPath(fx.tempDir.path(), std::string("schedule")));
        NT_VERIFY(flag.open(OpenWriteOnly));
    }
    const std::string descriptor1200Sha = std::string(64, 'd');
    if (mode == std::string("provisional")) {
        LocalFile flag(joinPath(fx.tempDir.path(), std::string("provisional")));
        NT_VERIFY(flag.open(OpenWriteOnly));
    }
    const std::string fetchLogPath = joinPath(fx.tempDir.path(), std::string("selfheal-fetch.log"));
    const std::string helperPath = joinPath(extDir, std::string("selfheal-helper.py"));
    const auto pyLit = [](const std::string &s) {
        return jsonStringInner(s);
    };
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/env python3
import hashlib, json, os, pathlib, sys

LOG_PATH = pathlib.Path(%1)
JPG_256_PATH = pathlib.Path(%2)
DESC_1200_SHA = %3
seq = 0
pending = {}
context = {}
staged = {}
import copy, threading, time
schedule = (JPG_256_PATH.parent / "schedule").exists()
release = JPG_256_PATH.parent / "release"
held = []
output = threading.Lock()

def send(kind, **fields):
    with output:
        print(json.dumps(dict(v=1, type=kind, **fields)), flush=True)

def release_group():
    while not release.exists():
        time.sleep(.005)
    for rid, result in held:
        reply(rid, **result)

def reply(rid, **result):
    send("reply", id=rid, result=result)

def req(tag, method, params):
    global seq
    seq += 1
    pending[seq] = tag
    send("request", id=seq, method=method, params=params, deadline_ms=4000)

for raw in sys.stdin:
    if not raw.strip():
        continue
    msg = json.loads(raw)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "org.example.selfhealart", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-sh", "name": "SelfHeal Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "resource.fetch"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            items = [
                {
                    "ref": {"service": "shsvc", "item": "recording", "key": "vid-pub-1"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "artwork": {"ref": "art-pub-v1", "w": 1200, "h": 1200, "sha256": DESC_1200_SHA},
                    "fields": {"title": "Public Catalogue Track", "duration_ms": 180000},
                    "listing": {"service": "shsvc", "item": "recording", "key": "vid-pub-1",
                                "scope": "public", "playable": True},
                },
                {
                    "ref": {"service": "shsvc", "item": "recording", "key": "vid-priv-1"},
                    "subject_kind": "recording",
                    "scope": "account",
                    "artwork": {"ref": "art-priv-v1"},
                    "fields": {"title": "Private Catalogue Track", "duration_ms": 185000},
                    "listing": {"service": "shsvc", "item": "recording", "key": "vid-priv-1",
                                "scope": "account", "playable": True},
                },
            ]
            if schedule:
                rows = []
                for i in range(36):
                    row = copy.deepcopy(items[0])
                    row["ref"]["key"] = row["listing"]["key"] = f"batch-{i}"
                    row["artwork"] = {"ref": f"batch-{i}"}
                    rows.append(row)
                items = rows
            reply(msg["id"], **context, items=items, next=None, total_count=len(items))
        elif method == "resource.fetch":
            ticket = params.get("ticket", "")
            ref = params.get("ref", "")
            item = params.get("item", "")
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"fetch:has_ref={'ref' in params}:ref={ref}:item={item}:target_side={params.get('target_side')}\n")
            if ref == "art-dead-only":
                send("reply", id=msg["id"], error=dict(context, code="unknown_item", message="Unknown artwork ref"))
                continue
            cache_dir = pathlib.Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
            rel = f"staged/{ticket}.jpg"
            full = cache_dir / rel
            full.parent.mkdir(parents=True, exist_ok=True)
            data = JPG_256_PATH.read_bytes()
            full.write_bytes(data)
            staged[ticket] = full
            actual_sha = hashlib.sha256(data).hexdigest()
            extra = {}
            if ref == "" and item == "vid-heal-1":
                extra["ref"] = "art-healed-1"
                extra["provisional"] = False
            elif ref == "art-pub-v1" and (JPG_256_PATH.parent / "provisional").exists():
                extra["provisional"] = True
            elif ref == "art-stale-1200" and item == "vid-heal-digest":
                extra["ref"] = "art-healed-digest"
                extra["provisional"] = True
            result = dict(context, ticket=ticket, path=rel, mime="image/jpeg",
                          size=len(data), sha256=actual_sha, **extra)
            if schedule and not release.exists():
                held.append((msg["id"], result))
                if len(held) == 6:
                    threading.Thread(target=release_group, daemon=True).start()
            else:
                reply(msg["id"], **result)
        elif method == "resource.consumed":
            ticket = params.get("ticket", "")
            p = staged.pop(ticket, None)
            if p is not None:
                p.unlink(missing_ok=True)
            reply(msg["id"], **context, ticket=ticket, released=True)
        elif method == "resource.clear_cache":
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write("clear_cache\n")
            reply(msg["id"], cleared=True, removed_files=2)
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unknown_method"))
)PY"); script = fmtArg3(script, pyLit(fetchLogPath), pyLit(jpg256Path), pyLit(descriptor1200Sha));
        const std::string bytes = script;
        NT_COMPARE(py.write(bytes), bytes.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Fixture SelfHeal Artwork")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("resource.fetch")})},
            {std::string("services"), Json::array({std::string("shsvc")})},
            {std::string("service_items"), Json::object({
                {std::string("recording"), Json::object({
                    {std::string("service"), std::string("shsvc")},
                    {std::string("item"), std::string("recording")},
                    {std::string("playable"), true},
                })},
            })},
            {std::string("destinations"), Json::array({Json::object({
                {std::string("id"), std::string("home")},
                {std::string("label"), std::string("Home")},
            })})},
        };
        LocalFile mf(joinPath(manifestDir, extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreEnv = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    auto *app = runtime.inlineRuntime();
    NT_VERIFY(app != nullptr && app->extensionHost() != nullptr && app->m_runtimeIpcV2 != nullptr);

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("selfheal-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("artwork")})},
    }), std::string("ok")));

    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    const Json enRep = admin.request(std::string("extensions-enable"), {{std::string("id"), extId}});
    NT_VERIFY2(jBool(enRep, std::string("ok")), std::string(jDump(enRep)).c_str());
    const Json connRep = admin.request(std::string("extensions-connect"), {{std::string("id"), extId}});
    NT_VERIFY2(jBool(connRep, std::string("ok")), std::string(jDump(connRep)).c_str());
    NT_VERIFY(waitForExtensionCatalogueReady(admin, extId));

    const Json openRep = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), extId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(jBool(openRep, std::string("ok")));
    const std::string routeId = jStr(openRep, std::string("route_id"));
    const Json browseRep = admin.request(std::string("extension-catalogue-browse"), {
        {std::string("route_id"), routeId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(jBool(browseRep, std::string("ok")));
    const std::string connId = jStr(jObj(browseRep, std::string("session")), std::string("connection_id"));
    const Json items = jArr(browseRep, std::string("items"));
    if (schedule) {
        auto *ipc = app->m_runtimeIpcV2;
        const auto log = [&] {
            LocalFile file(fetchLogPath);
            return file.open(OpenReadOnly) ? file.readAll() : std::string{};
        };
        const auto item = [&](int i, const std::string &key, bool critical = false) {
            return Json::object({
                {std::string("key"), key}, {std::string("source"), std::string("extension")}, {std::string("route_id"), routeId},
                {std::string("artwork_handle"), asObj(asObj(items.at(i))[std::string("artwork")])[std::string("handle")]},
                {std::string("tier"), 64}, {std::string("generation"), 1},
                {std::string("priority"), critical ? std::string("critical") : std::string("viewport")},
            });
        };
        NT_COMPARE(items.size(), 36);
        Json want = Json::array();
        for (int i = 0; i < items.size(); ++i) {
            want.push_back(item(i, std::to_string(i), i == 5 || i == 8));
        }
        want.push_back(item(0, std::string("duplicate"), true));
        const auto sync = [&](JsonIpcClient &client, const Json &rows) {
            return client.request(std::string("artwork-sync"), {{std::string("items"), rows}, {std::string("idle_ms"), 100}});
        };
        NT_VERIFY(asBool(admin.request(std::string("debug-telemetry-set"), {{std::string("enabled"), true}})[std::string("ok")]));
        NT_COMPARE(asInt(sync(admin, want)[std::string("pending")]), 37);
        // The helper withholds replies until the test releases the first group.
        NT_TRY_COMPARE_WITH_TIMEOUT(countSubstr(log(), "fetch:"), 6, 5000);
        const auto dispatched = splitChar(log(), '\n');
        const std::vector<int> expected{5, 8, 0, 1, 2, 3};
        for (int i = 0; i < expected.size(); ++i) {
            NT_VERIFY(dispatched.at(i).contains("ref=batch-" + std::to_string(expected.at(i)) + ":"));
        }
        NT_COMPARE(ipc->m_activeCatalogueArtwork.size(), std::size_t{6});
        NT_VERIFY(ipc->m_queuedCatalogueArtwork.empty());
        auto promoted = item(35, std::string("35"), true);
        want[35] = promoted;
        // The peer's independent demand keeps the physical fetch for item 0 alive.
        JsonIpcClient peer;
        NT_VERIFY(peer.connectTo(fx.socketPath));
        NT_VERIFY(asBool(peer.request(std::string("hello"), {{std::string("client_id"), std::string("peer")}, {std::string("access_tier"), std::string("admin")}})[std::string("ok")]));
        NT_VERIFY(asBool(peer.request(std::string("subscribe"))[std::string("ok")]));
        auto other = item(0, std::string("peer-copy"), true);
        // Separate catalogue handles can name the same public subject.
        const auto peerOpen = peer.request(std::string("extension-catalogue-open"), {
            {std::string("extension_id"), extId}, {std::string("destination"), std::string("home")}});
        NT_VERIFY(asBool(peerOpen[std::string("ok")]));
        const auto peerRoute = asStr(peerOpen[std::string("route_id")]);
        const auto peerPage = peer.request(std::string("extension-catalogue-browse"), {
            {std::string("route_id"), peerRoute}, {std::string("destination"), std::string("home")}});
        NT_VERIFY(asBool(peerPage[std::string("ok")]));
        NT_COMPARE(asArr(peerPage[std::string("items")]).size(), 36);
        other[std::string("route_id")] = peerRoute;
        other[std::string("artwork_handle")] = asObj(asObj(asArr(peerPage[std::string("items")]).at(0))[std::string("artwork")])[std::string("handle")];
        NT_COMPARE(asInt(sync(peer, Json::array({other}))[std::string("pending")]), 1);
        want.erase(want.end() - 1);
        want.erase(want.begin());
        auto replacement = item(34, std::string("1"));
        replacement[std::string("generation")] = 2;
        want[0] = replacement;
        NT_COMPARE(asInt(sync(admin, want)[std::string("pending")]), 35);
        RuntimeIpcV2::Version winner;
        if (conflict) {
            // One admitted request and one still awaiting a slot change descriptors.
            const std::string extIdStd = extId;
            const std::string uri = "muzaiten-ext:" + extIdStd + "/batch-";
            winner = ipc->artworkVersion(extIdStd, {}, uri + "5", "better", {}, false, false);
            const auto waiting = ipc->artworkVersion(extIdStd, {}, uri + "32", "better", {}, false, false);
            NT_VERIFY(winner && waiting);
        } else {
            // A Core evidence commit changes the library while service replies are in flight.
            ipc->notifyLibraryChanged();
        }
        LocalFile release(joinPath(fx.tempDir.path(), std::string("release")));
        NT_VERIFY(release.open(OpenWriteOnly));
        release.close();
        std::unordered_map<std::string, Json> seen;
        NT_VERIFY(admin.waitForEvent([&](const Json &ev) {
            if (ev[std::string("type")] != std::string("artwork-ready")) return false;
            for (const auto &value : asArr(ev[std::string("items")])) {
                const auto row = asObj(value);
                const auto key = asStr(row[std::string("key")]);
                const bool stale = conflict && (key == std::string("5") || key == std::string("32"));
                if (row[std::string("status")] == (stale ? std::string("superseded") : std::string("ready")))
                    seen[key] = row;
            }
            return seen.size() >= 35;
        }, 10000));
        NT_COMPARE(asInt(seen[std::string("1")][std::string("generation")]), 2);
        NT_VERIFY(!seen.contains(std::string("0")));
        NT_VERIFY(!seen.contains(std::string("duplicate")));
        NT_VERIFY(peer.waitForEvent([](const Json &ev) {
            if (ev[std::string("type")] != std::string("artwork-ready")) return false;
            const auto row = asObj(asArr(ev[std::string("items")]).at(0));
            return row[std::string("key")] == std::string("peer-copy") && row[std::string("status")] == std::string("ready");
        }, 5000));
        if (conflict) {
            NT_COMPARE(asInt(seen[std::string("5")][std::string("generation")]), 1);
            NT_COMPARE(asInt(seen[std::string("32")][std::string("generation")]), 1);
            NT_VERIFY(asStr(seen[std::string("5")][std::string("path")]).empty());
            NT_VERIFY(asStr(seen[std::string("5")][std::string("content_id")]).empty());
            NT_VERIFY(!log().contains("ref=batch-32:"));
            auto retry = item(5, std::string("retry-new-key"));
            retry[std::string("force_check")] = true;
            retry[std::string("generation")] = 3;
            const auto result = findSyncResultByKey(sync(admin, Json::array({retry})), std::string("retry-new-key"));
            NT_COMPARE(asStr(result[std::string("status")]), std::string("transient_missing"));
            NT_COMPARE(asInt(result[std::string("generation")]), 3);
            NT_VERIFY(winner->current);

            // A second surface may finish publishing before the original
            // immediately reissues the withdrawn descriptor without force.
            const auto pixels = makeGradientCoverJpegBytes(256, 256, 13);
            const auto digest = std::string(nt::sha256Hex(std::span<const std::uint8_t>(pixels)));
            NT_VERIFY(!pixels.empty() && digest != jpg256Sha);
            const std::string extIdStd = extId;
            RuntimeIpcV2::PendingExtensionArtworkRequest newer;
            newer.extensionId = extIdStd;
            newer.subjectUri = "muzaiten-ext:" + extIdStd + "/batch-5";
            newer.artworkRef = newer.requestedRef = winner->ref;
            newer.tier = 64;
            newer.version = winner;
            newer.epoch = ipc->m_artworkEvidenceEpoch;
            newer.transport = ipc->artworkTransport(extIdStd);
            std::string published;
            newer.reply = [&](const muzaiten::native::Json &reply) { published = jStr(reply, "content_id"); };
            ipc->ingestExtensionArtworkBytes(std::move(newer), pixels, digest);
            NT_TRY_COMPARE_WITH_TIMEOUT(published, digest, 5000);
            const auto beforeRetry = countSubstr(log(), "fetch:");
            const auto ordinary = findSyncResultByKey(sync(admin, Json::array({item(5, std::string("5"))})), std::string("5"));
            NT_VERIFY(winner->current);
            NT_COMPARE(asStr(ordinary[std::string("status")]), std::string("ready"));
            NT_COMPARE(asStr(ordinary[std::string("content_id")]), digest);
            NT_COMPARE(countSubstr(log(), "fetch:"), beforeRetry);
            peer.close();
            admin.close();
            runtime.shutdown();
            NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
            return;
        }
        NT_COMPARE(countSubstr(log(), "fetch:"), 36);
        NT_VERIFY(splitChar(log(), '\n').at(6).contains("ref=batch-35:"));
        NT_VERIFY(!ipc->ensureArtworkStore()->probeExtensionSubject(
            extId, "", (std::string("muzaiten-ext:") + extId + std::string("/batch-1")), 64).hit);
        const auto warm = sync(admin, want);
        NT_COMPARE(asArr(warm[std::string("results")]).size(), 35);
        NT_COMPARE(asInt(findSyncResultByKey(warm, std::string("1"))[std::string("generation")]), 2);
        NT_COMPARE(countSubstr(log(), "fetch:"), 36);
        const auto off = admin.request(std::string("debug-telemetry-set"), {{std::string("enabled"), false}});
        LocalFile trace(asStr(off[std::string("trace_path")]));
        NT_VERIFY(trace.open(OpenReadOnly));
        const auto records = trace.readAll();
        NT_VERIFY(!records.contains("peer-copy"));
        NT_VERIFY(!records.contains("batch-35"));
        int deliveries = 0;
        for (const auto &line : splitChar(records, '\n')) {
            const auto ev = asObj(jParse(line));
            if (ev[std::string("event")] != std::string("delivery")) continue;
            const auto fields = asObj(ev[std::string("fields")]);
            NT_VERIFY(asInt64(fields[std::string("wait_us")], -1) >= 0);
            NT_VERIFY(asInt64(fields[std::string("dispatch_us")], -1) >= 0);
            NT_VERIFY(asInt64(fields[std::string("ready_us")], -1) >= 0);
            NT_VERIFY(asStr(ev[std::string("subject_key")]).empty());
            ++deliveries;
        }
        NT_COMPARE(deliveries, 36);

        // A staged result is still revocable until its main-thread callback.
        const std::string extIdStd = extId;
        const std::string lateUri = "muzaiten-ext:" + extIdStd + "/late";
        auto prior = ipc->artworkVersion(extIdStd, {}, lateUri, "old", {}, false, false);
        RuntimeIpcV2::PendingExtensionArtworkRequest request;
        request.extensionId = extIdStd;
        request.subjectUri = lateUri;
        request.artworkRef = "old";
        request.epoch = ipc->m_artworkEvidenceEpoch;
        request.version = prior;
        request.transport = ipc->artworkTransport(extIdStd);
        std::string lateStatus;
        request.reply = [&](const muzaiten::native::Json &result) { lateStatus = jStr(result, "status"); };
        ipc->ingestExtensionArtworkBytes(std::move(request), jpg256Vec, jpg256Sha);
        const auto next = ipc->artworkVersion(extIdStd, {}, lateUri, "new", {}, false, false);
        NT_VERIFY(next != prior);
        NT_TRY_COMPARE_WITH_TIMEOUT(lateStatus, std::string("superseded"), 5000);
        NT_VERIFY(!ipc->ensureArtworkStore()->probeExtensionSubject(
            extIdStd, "", lateUri, 256).hit);
        NT_VERIFY(!ipc->ensureArtworkStore()->probeExtension(
            extIdStd, "", "old", "", 256).hit);
        peer.close();
        admin.close();
        runtime.shutdown();
        NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
        return;
    }
    NT_COMPARE(items.size(), 2);
    const std::string pubHandle = jStr(jObj(asObj(items.at(0)), std::string("artwork")), std::string("handle"));
    const std::string privHandle = jStr(jObj(asObj(items.at(1)), std::string("artwork")), std::string("handle"));

    const auto readLog = [&fetchLogPath]() {
        LocalFile f(fetchLogPath);
        return f.open(OpenReadOnly) ? std::string(f.readAll()) : std::string{};
    };

    // Seed a held Core recording so we also verify held-Core signing linkage when browsing a
    // catalogue track card whose subject_uri matches a held Core track (without passing recording_id).
    NT_VERIFY(jBool(admin.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const Json st = admin.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok")) && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object()
            && jInt(st, std::string("pending_fill_count")) == 0;
    }, 15000));
    std::string heldRecId;
    NT_VERIFY(nt::waitFor([&] {
        const Json tracksRep = admin.request(std::string("library-tracks"));
        for (const Json &v : jArr(tracksRep, std::string("tracks"))) {
            const Json t = asObj(v);
            if (jStr(t, std::string("title")) == std::string("Aurora")) {
                heldRecId = jStr(t, std::string("recording_id"));
            }
        }
        return heldRecId.starts_with(std::string("recording_"));
    }, 10000));

    const std::string pubUri = std::string("muzaiten-ext:") + extId + std::string("/vid-pub-1");
    const auto resolvePublic = [&](bool force = false, int side = 256) {
        return admin.request(std::string("artwork-resolve"), {
            {std::string("source"), std::string("extension")}, {std::string("route_id"), routeId},
            {std::string("artwork_handle"), pubHandle}, {std::string("size"), side}, {std::string("delivery"), std::string("path")},
            {std::string("force_check"), force},
        }, 10000);
    };
    auto *ipc = app->runtimeIpcV2();
    const bool unavailable = mode == std::string("unavailable");
    const bool late = mode == std::string("warm") || mode == std::string("resident") || mode == std::string("binding") || unavailable;
    if (late) {
        for (int i = 0; i < 3; ++i)
            NT_COMPARE(jStr(resolvePublic(false, unavailable ? 512 : 256), std::string("content_id")), jpg256Sha);
        NT_TRY_VERIFY_WITH_TIMEOUT(ipc->m_inFlightArtworkSignKeys.empty(), 5000);
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        NT_VERIFY(core);
        const auto before = core->resolveArtworkForSubject(heldRecId, "", true);
        NT_VERIFY(before && before->direct.empty());
        // Exercise a missed admission at binding and recover through the next ordinary demand.
        if (unavailable) {
            // Model a process restart with only the rendition and its
            // persistent aliases available to the foreground catalogue.
            ipc->resetArtworkEvidence();
        } else if (mode != std::string("binding")) {
            std::scoped_lock lock(ipc->m_artworkSignMutex);
            ipc->m_artworkSignQueuedBytes = RuntimeIpcV2::kMaxArtworkSignBytes;
        }
    }
    {
        Track heldLink;
        heldLink.path = pubUri;
        heldLink.title = "Public Catalogue Track";
        heldLink.extensionListing = TrackListingIdentity{"shsvc", "vid-pub-1", {}, {}, {}, false};
        LocalCatalogueIdentity cat;
        cat.recording = heldRecId;
        cat.canonicalRecording = heldRecId;
        cat.observedRecording = heldRecId;
        heldLink.localCatalogue = cat;
        app->rememberExtensionTrackMetadata(heldLink);
    }

    if (late && !unavailable && mode != std::string("binding")) {
        ipc->notifyExtensionArtworkBound(pubUri, {});
        NT_VERIFY(ipc->m_inFlightArtworkSignKeys.empty());
        {
            std::scoped_lock lock(ipc->m_artworkSignMutex);
            ipc->m_artworkSignQueuedBytes = 0;
        }
        ipc->notifyExtensionArtworkBound(pubUri, connId);
        NT_VERIFY(ipc->m_inFlightArtworkSignKeys.empty());
    }
    if (unavailable) {
        ipc->notifyExtensionArtworkBound(pubUri, {});
        NT_COMPARE(countSubstr(readLog(), std::string("vid-pub-1")), 1);
        for (int i = 0; i < 3; ++i)
            NT_COMPARE(jStr(resolvePublic(), std::string("content_id")), jpg256Sha);
        NT_TRY_COMPARE_WITH_TIMEOUT(countSubstr(readLog(), std::string("vid-pub-1")), 2, 4000);
    } else if (mode == std::string("binding")) {
        // Binding alone must reconcile the prior delivery without another request.
        NT_VERIFY(!ipc->m_inFlightArtworkSignKeys.empty() || !ipc->m_submittedArtworkSignKeys.empty());
    } else if (mode == std::string("resident")) {
        const auto reply = admin.request(std::string("artwork-sync"), {
            {std::string("items"), Json::array({Json::object({
                {std::string("key"), std::string("resident")}, {std::string("source"), std::string("extension")},
                {std::string("media_uri"), pubUri}, {std::string("extension_id"), extId},
                {std::string("resident"), true}, {std::string("content_id"), jpg256Sha}, {std::string("tier"), 256},
            })})},
        });
        NT_VERIFY(jBool(reply, std::string("ok")));
        NT_VERIFY(jArr(reply, std::string("results")).empty());
    } else {
        const auto pubCatRep = resolvePublic();
        NT_VERIFY(jBool(pubCatRep, std::string("ok")));
        NT_COMPARE(jStr(pubCatRep, std::string("status")), std::string("ready"));
        NT_COMPARE(jStr(pubCatRep, std::string("content_id")), jpg256Sha);
    }
    NT_COMPARE(countSubstr(readLog(), std::string("vid-pub-1")), unavailable ? 2 : 1);
    if (mode == std::string("provisional")) {
        NT_COMPARE(jStr(resolvePublic(), std::string("content_id")), jpg256Sha);
        ipc->notifyExtensionArtworkBound(pubUri, {});
        NT_TRY_VERIFY_WITH_TIMEOUT(ipc->m_inFlightArtworkSignKeys.empty(), 5000);
        NT_VERIFY(ipc->m_pendingArtworkObservations.empty());
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        NT_VERIFY(core);
        const auto result = core->resolveArtworkForSubject(heldRecId, "", true);
        NT_VERIFY(result && result->direct.empty());
        runtime.shutdown();
        NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
        return;
    }
    if (unavailable)
        NT_COMPARE(countSubstr(readLog(), std::string("fetch:has_ref=True:ref=art-pub-v1:item=vid-pub-1:target_side=512")), 2);
    else
        NT_VERIFY(readLog().contains(std::string("fetch:has_ref=True:ref=art-pub-v1:item=vid-pub-1:target_side=256")));
    NT_VERIFY(nt::waitFor([&] {
        app->m_runtimeIpcV2->flushSignedArtworkObservationsNow();
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto res = core->resolveArtworkForSubject(heldRecId, "", true);
        return res && !res->direct.empty()
            && res->direct.front().sha256Hex == jpg256Sha
            && !res->direct.front().placeholderBytes.empty()
            && !res->direct.front().paletteBytes.empty();
    }, 8000));

    if (late) {
        if (unavailable) {
            ipc->resetArtworkEvidence();
            NT_COMPARE(jStr(resolvePublic(), std::string("content_id")), jpg256Sha);
            NT_VERIFY(ipc->m_activeCatalogueArtwork.empty());
        }
        NT_COMPARE(countSubstr(readLog(), std::string("vid-pub-1")), unavailable ? 2 : 1);
        runtime.shutdown();
        NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
        return;
    }
    const Json pubSyncRotated = admin.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("pub-rotated-key")},
            {std::string("source"), std::string("extension")},
            {std::string("media_uri"), pubUri},
            {std::string("extension_id"), extId},
            {std::string("artwork_ref"), std::string("art-rotated-v99")},
            {std::string("priority"), std::string("viewport")},
            {std::string("tier"), 256},
        })})},
    });
    NT_VERIFY(jBool(pubSyncRotated, std::string("ok")));
    const Json pubRotatedRes = findSyncResultByKey(pubSyncRotated, std::string("pub-rotated-key"));
    NT_COMPARE(jStr(pubRotatedRes, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(pubRotatedRes, std::string("content_id")), jpg256Sha);
    NT_COMPARE(countSubstr(readLog(), std::string("vid-pub-1")), 1);

    // 2. Catalogue handle fetch for account-scoped track populates ext_subject_alias ONLY under connId:
    //    public lookup (empty connection_id) MUST NOT read it; own-account lookup hits immediately!
    const Json privCatRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("route_id"), routeId},
        {std::string("artwork_handle"), privHandle},
        {std::string("size"), 256},
        {std::string("delivery"), std::string("path")},
    }, 10000);
    NT_VERIFY(jBool(privCatRep, std::string("ok")));
    NT_COMPARE(jStr(privCatRep, std::string("status")), std::string("ready"));

    const std::string privUri = std::string("muzaiten-ext:") + extId + std::string("/vid-priv-1");
    const auto pubProbePriv = app->m_runtimeIpcV2->ensureArtworkStore()->probeExtensionSubject(
        extId, "", privUri, 256, false, false);
    NT_VERIFY2(!pubProbePriv.hit, "Public probeExtensionSubject must never leak account-scoped artwork");
    const auto acctProbePriv = app->m_runtimeIpcV2->ensureArtworkStore()->probeExtensionSubject(
        extId, connId, privUri, 256, false, false);
    NT_VERIFY(acctProbePriv.hit);

    // A public card with a coincidentally equal reference cannot promote
    // the private card's content through a secondary alias lookup.
    auto *store = ipc->ensureArtworkStore();
    const auto ext = extId;
    const auto publicOther = pubUri + std::string("-other");
    const auto syncCover = [&](const std::string &uri, const std::string &ref, const std::string &digest) {
        const auto response = admin.request(std::string("artwork-sync"), {
            {std::string("idle_ms"), 0}, {std::string("items"), Json::array({Json::object({
                {std::string("key"), uri}, {std::string("source"), std::string("extension")}, {std::string("media_uri"), uri},
                {std::string("extension_id"), extId}, {std::string("artwork_ref"), ref}, {std::string("artwork_sha256"), digest},
                {std::string("tier"), 256}, {std::string("priority"), std::string("viewport")}})})}});
        return findSyncResultByKey(response, uri);
    };
    const auto other = syncCover(publicOther, std::string("art-priv-v1"), {});
    NT_VERIFY(other[std::string("status")] != std::string("ready"));
    NT_VERIFY(!store->probeExtensionSubject(ext, {}, publicOther, 256).hit);
    NT_VERIFY(asBool(admin.request(std::string("artwork-sync"), {{std::string("items"), Json::array()}})[std::string("ok")]));

    const auto newBytes = makeGradientCoverJpegBytes(256, 256, 49);
    const auto newSha = std::string(nt::sha256Hex(std::span<const std::uint8_t>(newBytes)));
    NT_VERIFY(newSha != jpg256Sha);
    std::atomic_bool staged{false};
    store->ingestExtensionBytesAsync(ext, {}, "art-real", newBytes, newSha, 256, false,
        muzaiten::artwork::Priority::Critical, false, [&](auto) { staged.store(true); });
    NT_TRY_VERIFY_WITH_TIMEOUT(staged.load(), 5000);
    for (int arm = 0; arm < 4; ++arm) {
        const auto uri = pubUri + std::string("-replacement-") + std::to_string(arm);
        store->recordExtensionSubjectAlias(ext, {}, uri, jpg256Sha,
                                           "art-old", (arm & 1) != 0);
        const auto cover = syncCover(uri, std::string("art-real"), arm >= 2 ? newSha : std::string{});
        NT_COMPARE(asStr(cover[std::string("content_id")]), newSha);
        NT_COMPARE(store->probeExtensionSubject(ext, {}, uri, 256).contentId, newSha);
    }

    // 3. Empty ref + non-empty item on artwork-resolve / resource.fetch does NOT fail with invalid_ref,
    //    omits "ref", sends "item", and heals track's extensionArtworkRef in metadata cache & live Queue!
    const std::string healUri = std::string("muzaiten-ext:") + extId + std::string("/vid-heal-1");
    Track healTrack;
    healTrack.path = healUri;
    healTrack.title = "Refless Heal Track";
    healTrack.extensionConnectionId = connId;
    app->m_player->resetQueue({healTrack}, 0);
    app->m_player->presentTrack(healTrack);

    const Json healRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("media_uri"), healUri},
        {std::string("extension_id"), extId},
        {std::string("connection_id"), connId},
        {std::string("artwork_ref"), std::string{}},
        {std::string("size"), 256},
        {std::string("delivery"), std::string("path")},
    }, 10000);
    NT_VERIFY2(jBool(healRep, std::string("ok")),
             std::string(jDump(healRep)).c_str());
    NT_COMPARE(jStr(healRep, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(healRep, std::string("content_id")), jpg256Sha);
    NT_VERIFY(readLog().contains(std::string("fetch:has_ref=False:ref=:item=vid-heal-1:target_side=256")));
    NT_COMPARE(app->m_player->queue().at(0).extensionArtworkRef, std::string("art-healed-1"));
    NT_COMPARE(app->m_player->queue().at(0).extensionArtworkProvisional, false);
    const auto healedHint = app->lookupCachedExtensionArtwork(healUri, connId);
    NT_VERIFY(healedHint.has_value());
    NT_COMPARE(healedHint->artworkRef, std::string("art-healed-1"));

    // Provisional incoming ref must NEVER overwrite a live non-provisional ref on metadata cache or Queue.
    {
        Track provAttempt = healTrack;
        provAttempt.extensionArtworkRef = "art-provisional-fallback";
        provAttempt.extensionArtworkProvisional = true;
        app->rememberExtensionTrackMetadata(std::vector<Track>{provAttempt}, nullptr, /*patchLiveQueue=*/true);
        NT_COMPARE(app->m_player->queue().at(0).extensionArtworkRef, std::string("art-healed-1"));
        NT_COMPARE(app->m_player->queue().at(0).extensionArtworkProvisional, false);
        const auto afterProvHint = app->lookupCachedExtensionArtwork(healUri, connId);
        NT_VERIFY(afterProvHint.has_value());
        NT_COMPARE(afterProvHint->artworkRef, std::string("art-healed-1"));
    }

    // 4. Digest reset bug fix: targetTier=1200 with stale 1200px sha256 + different reply "ref" must SUCCEED!
    ExtensionArtwork::VerifiedBytes digestVerified;
    std::string digestErr;
    bool digestDone = false;
    const auto reqId = app->extensionHost()->requestTrackArtworkBytes(
        extId, connId, "art-stale-1200",
        [&](ExtensionArtwork::VerifiedBytes verified, std::string err) {
            digestVerified = std::move(verified);
            digestErr = std::string(err);
            digestDone = true;
        },
        descriptor1200Sha, /*targetTier=*/1200, /*highPriority=*/true, "vid-heal-digest");
    NT_VERIFY(reqId != 0);
    NT_TRY_VERIFY_WITH_TIMEOUT(digestDone, 10000);
    NT_VERIFY2(digestErr.empty(), std::string(digestErr).c_str());
    NT_VERIFY(!digestVerified.encoded.empty());
    NT_COMPARE(digestVerified.resolvedRef, std::string("art-healed-digest"));
    NT_COMPARE(digestVerified.provisional, true);

    // 5. Dead ref error (unknown_item) marks ref dead and allows replacement.
    const std::string deadUri = std::string("muzaiten-ext:") + extId + std::string("/vid-dead-1");
    Track deadTrack;
    deadTrack.path = deadUri;
    deadTrack.title = "Dead Ref Track";
    deadTrack.extensionConnectionId = connId;
    deadTrack.extensionArtworkRef = "art-dead-only";
    app->rememberExtensionTrackMetadata(deadTrack);
    app->m_player->resetQueue({healTrack, deadTrack}, 0);
    // Keep healTrack's healed ref in queue row 0.
    app->healExtensionTrackArtworkRef(healUri, extId, connId,
                                      "art-healed-1", jpg256Sha, false, {}, false);

    const Json deadRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("media_uri"), deadUri},
        {std::string("extension_id"), extId},
        {std::string("connection_id"), connId},
        {std::string("artwork_ref"), std::string("art-dead-only")},
        {std::string("size"), 256},
    }, 10000);
    NT_VERIFY(jBool(deadRep, std::string("ok")));
    NT_COMPARE(jStr(deadRep, std::string("status")), std::string("transient_missing"));
    NT_VERIFY(!deadRep.contains(std::string("avg_rgb")));
    NT_COMPARE(app->m_player->queue().at(1).extensionArtworkRefDead, true);
    NT_VERIFY(!app->lookupCachedExtensionArtwork(deadUri, connId).has_value());

    // 6. artwork-cache-clear clears ArtworkStore (including ext_subject_alias), preserves valid refs on
    //    metadata cache & live Queue, sends resource.clear_cache to extension, and emits invalidated: true!
    admin.clearEvents();
    const Json clearRep = admin.request(std::string("artwork-cache-clear"));
    NT_VERIFY(jBool(clearRep, std::string("ok")));
    NT_COMPARE(jBool(clearRep, std::string("cleared")), true);
    NT_VERIFY(admin.waitForEvent([](const Json &ev) {
        return jStr(ev, std::string("domain")) == std::string("artwork")
            && jBool(ev, std::string("invalidated"));
    }, 5000));
    NT_TRY_VERIFY_WITH_TIMEOUT(readLog().contains(std::string("clear_cache")), 5000);

    // ext_subject_alias was wiped.
    const auto afterClearPub = app->m_runtimeIpcV2->ensureArtworkStore()->probeExtensionSubject(
        extId, "", pubUri, 256, false, true);
    NT_VERIFY(!afterClearPub.hit);

    // Valid ref on live Queue & metadata cache is PRESERVED (while sha256 hint cleared for fresh re-fetch).
    NT_COMPARE(app->m_player->queue().at(0).extensionArtworkRef, std::string("art-healed-1"));
    const auto postClearHint = app->lookupCachedExtensionArtwork(healUri, connId);
    NT_VERIFY(postClearHint.has_value());
    NT_COMPARE(postClearHint->artworkRef, std::string("art-healed-1"));
    NT_VERIFY(postClearHint->artworkSha256.empty());

    admin.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::artworkCacheClearToleratesUnknownMethod()
{
    const std::string python = findExecStr(std::string("python3"));
    if (python.empty()) NT_SKIP("python3 is not available");

    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    fx.selectEndpoint();

    const std::string extId = std::string("org.example.noclearcache");
    const std::string extDir = joinPath(fx.stateRoot, std::string("data/extensions"));
    const std::string manifestDir = extDir;
    NT_VERIFY(mkpath(extDir));

    const std::string logPath = joinPath(fx.tempDir.path(), std::string("noclear-log.txt"));
    const std::string helperPath = joinPath(extDir, std::string("noclear-helper.py"));
    const auto pyLit = [](const std::string &s) {
        return jsonStringInner(s);
    };
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/env python3
import json, pathlib, sys
LOG_PATH = pathlib.Path(%1)
seq = 0
pending = {}
context = {}
def send(kind, **fields):
    print(json.dumps(dict(v=1, type=kind, **fields)), flush=True)
for raw in sys.stdin:
    if not raw.strip():
        continue
    msg = json.loads(raw)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "org.example.noclearcache", "version": "1.0.0"},
             capabilities=msg["granted"])
        seq += 1
        pending[seq] = "connect"
        send("request", id=seq, method="connections.open", params={"account": "acct-nc", "name": "NoClear"}, deadline_ms=4000)
    elif kind == "reply":
        if pending.pop(msg["id"], None) == "connect":
            data = msg.get("result", {})
            context = {"connection": data["connection"], "generation": data["generation"]}
            send("notify", name="status", data=dict(context, capability="resource.fetch", state="ready"))
    elif kind == "request":
        if method == "resource.clear_cache":
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write("saw_clear_cache_unknown\n")
            send("reply", id=msg["id"], error={"code": "unknown_method", "message": "not implemented"})
        elif method == "shutdown":
            send("reply", id=msg["id"], result={})
            break
        else:
            send("reply", id=msg["id"], error={"code": "unknown_method"})
)PY"); script = fmtArg1(script, pyLit(logPath));
        const std::string bytes = script;
        NT_COMPARE(py.write(bytes), bytes.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Fixture No Clear Cache")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("resource.fetch")})},
        };
        LocalFile mf(joinPath(manifestDir, extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    auto *app = runtime.inlineRuntime();
    NT_VERIFY(app != nullptr && app->extensionHost() != nullptr);

    std::vector<std::string> notices;
    auto noticeConn = app->extensionHost()->notice.connectScoped(
        [&](const std::string &msg, int) { notices.push_back(std::string(msg)); });

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("noclear-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), extId}}), std::string("ok")));
    const auto deferred = admin.request(std::string("artwork-cache-clear"));
    NT_VERIFY(jBool(deferred, std::string("ok")));
    NT_COMPARE(jInt(deferred, std::string("extension_requests_deferred")), 1);
    NT_COMPARE(jInt(deferred, std::string("extension_requests_sent")), 0);
    NT_VERIFY(!nt::fileExists(logPath));
    NT_VERIFY(jBool(admin.request(std::string("extensions-connect"), {{std::string("id"), extId}}), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const auto exts = jArr(admin.request(std::string("extensions-status")), std::string("extensions"));
        for (const auto &v : exts) {
            const auto o = asObj(v);
            if (jStr(o, std::string("id")) != extId) continue;
            for (const auto &rv : jArr(o, std::string("readiness"))) {
                const auto ro = asObj(rv);
                if (jStr(ro, std::string("capability")) == std::string("resource.fetch")
                    && jStr(ro, std::string("state")) == std::string("ready")) {
                    return true;
                }
            }
        }
        return false;
    }, 10000));

    NT_TRY_VERIFY_WITH_TIMEOUT(nt::fileExists(logPath), 5000);
    const Json clearRep = admin.request(std::string("artwork-cache-clear"));
    NT_VERIFY(jBool(clearRep, std::string("ok")));
    NT_COMPARE(jBool(clearRep, std::string("cleared")), true);
    NT_COMPARE(jInt(clearRep, std::string("extension_requests_sent")), 1);
    NT_COMPARE(jInt(clearRep, std::string("extension_requests_deferred")), 0);
    NT_TRY_VERIFY_WITH_TIMEOUT([&] {
        LocalFile f(logPath);
        return f.open(OpenReadOnly) && countSubstr(f.readAll(), "saw_clear_cache_unknown") == 2;
    }(), 5000);
    // Give event loop a tick to confirm unknown_method does not emit any error notice.
    NT_WAIT(150);
    NT_VERIFY2(notices.empty(), joinVec(notices, "; ").c_str());

    admin.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

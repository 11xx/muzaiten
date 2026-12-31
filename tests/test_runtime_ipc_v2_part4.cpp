#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

void RuntimeIpcV2Test::extensionSettingsIpcContract()
{
    const std::string python = findExecStr(std::string("python3"));
    if (python.empty()) NT_SKIP("python3 is not available");

    const std::string envSample = envStr("MUZAITEN_PREFERENCES_SAMPLE_MANIFEST");
    const std::string samplePath = !envSample.empty()
        ? envSample
        : std::filesystem::weakly_canonical(std::filesystem::path(nt::executableDir()) / "../../tests/fixtures/extension_preferences_sample.extension.json").string();
    const std::string helperSrc = (std::filesystem::path(samplePath).parent_path() / "extension_preferences_fixture.py").string();
    NT_VERIFY2(nt::fileExists(samplePath), std::string(samplePath).c_str());
    NT_VERIFY2(::access(helperSrc.c_str(), X_OK) == 0, helperSrc.c_str());

    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    fx.selectEndpoint();

    const std::string extDir = joinPath(fx.stateRoot, std::string("data/extensions"));
    NT_VERIFY(mkpath(extDir));
    const std::string helperDst = joinPath(extDir, std::string("extension_preferences_fixture.py"));
    NT_VERIFY(copyFileOverwrite(helperSrc, helperDst));
    NT_VERIFY(chmodFile(helperDst, 0700));

    const std::string declId = std::string("example.preferences");
    NT_VERIFY(copyFileOverwrite(samplePath, joinPath(extDir, declId + std::string(".extension.json"))));

    const std::string undeclId = std::string("example.undeclared");
    {
        const Json m{
            {std::string("manifest_version"), 1},
            {std::string("id"), undeclId},
            {std::string("name"), std::string("Undeclared Sample")},
            {std::string("version"), std::string("1.0")},
            {std::string("executable"), std::string("./extension_preferences_fixture.py")},
            {std::string("args"), Json::array({std::string("--id"), undeclId, std::string("--version"), std::string("1.0")})},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("actions")})},
            {std::string("actions"), Json::array({Json::object({
                {std::string("id"), std::string("inspect-settings")},
                {std::string("label"), std::string("Inspect settings")},
                {std::string("placement"), std::string("extensions-menu")},
                {std::string("input"), std::string("none")},
            })})},
        };
        LocalFile mf(joinPath(extDir, undeclId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(m);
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

    // 1. Non-admin tiers are refused with unauthorized-tier.
    for (const std::string &tier : {std::string("diagnostic"), std::string("semantic"), std::string("interactive")}) {
        JsonIpcClient restricted;
        NT_VERIFY(restricted.connectTo(fx.socketPath));
        NT_VERIFY(jBool(restricted.request(std::string("hello"), {
            {std::string("client_id"), std::string("settings-tier-") + tier},
            {std::string("access_tier"), tier},
        }), std::string("ok")));
        const auto getRep = restricted.request(std::string("extension-settings-get"), {{std::string("extension_id"), declId}});
        NT_VERIFY(!jBool(getRep, std::string("ok")));
        NT_COMPARE(jStr(getRep, std::string("code")), std::string("unauthorized-tier"));
        const auto setRep = restricted.request(std::string("extension-settings-set"), {
            {std::string("extension_id"), declId},
            {std::string("reset"), true},
        });
        NT_VERIFY(!jBool(setRep, std::string("ok")));
        NT_COMPARE(jStr(setRep, std::string("code")), std::string("unauthorized-tier"));
        restricted.close();
    }

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    const Json helloRep = admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("settings-admin")},
        {std::string("access_tier"), std::string("admin")},
    });
    NT_VERIFY(jBool(helloRep, std::string("ok")));
    NT_VERIFY(jArrContains(jArr(helloRep, std::string("v2_capabilities")), std::string("extensions-settings")));

    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("extensions")})},
    }), std::string("ok")));

    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));

    // 2. Offline get while disabled returns exact wire schema and defaults without starting helper.
    const Json getInit = admin.request(std::string("extension-settings-get"), {{std::string("extension_id"), declId}});
    NT_VERIFY2(jBool(getInit, std::string("ok")), std::string(jDump(getInit)).c_str());
    NT_COMPARE(jStr(getInit, std::string("extension_id")), declId);
    NT_COMPARE(jBool(getInit, std::string("restart_required")), false);
    const Json settingsArr = jArr(getInit, std::string("settings"));
    NT_COMPARE(settingsArr.size(), 4);
    NT_COMPARE(jStr(asObj(settingsArr[0]), std::string("type")), std::string("bool"));
    NT_VERIFY(asObj(settingsArr[0]).contains(std::string("description")));
    NT_COMPARE(jStr(asObj(settingsArr[1]), std::string("type")), std::string("choice"));
    NT_COMPARE(jArr(asObj(settingsArr[1]), std::string("options")).size(), 3);
    NT_COMPARE(jStr(asObj(settingsArr[2]), std::string("type")), std::string("int"));
    NT_COMPARE(jInt(asObj(settingsArr[2]), std::string("min")), 10);
    NT_COMPARE(jInt(asObj(settingsArr[2]), std::string("max")), 200);
    NT_COMPARE(jInt(asObj(settingsArr[2]), std::string("step")), 10);
    NT_COMPARE(jStr(asObj(settingsArr[3]), std::string("type")), std::string("text"));
    NT_VERIFY(!asObj(settingsArr[3]).contains(std::string("description")));
    NT_COMPARE(jInt(asObj(settingsArr[3]), std::string("max_length")), 16);
    NT_COMPARE(jStr(jObj(getInit, std::string("values")), std::string("preferred_codec")), std::string("opus"));

    const std::string launchesPath = joinPath(fx.stateRoot, std::string("state/extensions/") + declId + std::string("/launches"));
    NT_VERIFY(!nt::fileExists(launchesPath));

    // 3. Offline set while disabled persists values and publishes extensions domain delta.
    subscriber.clearEvents();
    const Json setOffline = admin.request(std::string("extension-settings-set"), {
        {std::string("extension_id"), declId},
        {std::string("values"), Json::object({
            {std::string("prefer_high_quality"), false},
            {std::string("preferred_codec"), std::string("aac")},
            {std::string("catalogue_page_size"), 120},
            {std::string("content_region"), std::string("JP")},
        })},
    });
    NT_VERIFY2(jBool(setOffline, std::string("ok")), std::string(jDump(setOffline)).c_str());
    NT_COMPARE(jStr(setOffline, std::string("extension_id")), declId);
    NT_COMPARE(jBool(setOffline, std::string("restart_required")), false);
    NT_COMPARE(jStr(jObj(setOffline, std::string("values")), std::string("preferred_codec")), std::string("aac"));
    NT_VERIFY(!nt::fileExists(launchesPath));
    NT_VERIFY(subscriber.waitForEvent([&declId](const Json &ev) {
        return jStr(ev, std::string("domain")) == std::string("extensions")
            && jArrContains(jArr(ev, std::string("changed_keys")), std::string("settings"))
            && jStr(ev, std::string("extension_id")) == declId;
    }, 5000));

    // 4. Strict validation rejections leave persisted values unchanged.
    NT_COMPARE(jStr(admin.request(std::string("extension-settings-get")), std::string("code")), std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("extension-settings-get"), {{std::string("extension_id"), 123}}), std::string("code")),
             std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("extension-settings-get"), {{std::string("extension_id"), std::string("no.such.ext")}}), std::string("code")),
             std::string("not-found"));
    NT_COMPARE(jStr(admin.request(std::string("extension-settings-set"), {{std::string("extension_id"), declId}}), std::string("code")),
             std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("extension-settings-set"), {
        {std::string("extension_id"), declId}, {std::string("reset"), true}, {std::string("values"), Json::object()},
    }), std::string("code")), std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("extension-settings-set"), {
        {std::string("extension_id"), declId}, {std::string("reset"), std::string("yes")},
    }), std::string("code")), std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("extension-settings-set"), {
        {std::string("extension_id"), declId}, {std::string("values"), Json::array()},
    }), std::string("code")), std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("extension-settings-set"), {
        {std::string("extension_id"), declId}, {std::string("values"), Json::object({{std::string("catalogue_page_size"), 205}})},
    }), std::string("code")), std::string("invalid-request"));

    // Undeclared extension returns empty settings and rejects unknown keys.
    const Json undeclGet = admin.request(std::string("extension-settings-get"), {{std::string("extension_id"), undeclId}});
    NT_VERIFY(jBool(undeclGet, std::string("ok")));
    NT_COMPARE(jArr(undeclGet, std::string("settings")).size(), 0);
    NT_COMPARE(jObj(undeclGet, std::string("values")).size(), 0);
    NT_COMPARE(jBool(undeclGet, std::string("restart_required")), false);
    NT_COMPARE(jStr(admin.request(std::string("extension-settings-set"), {
        {std::string("extension_id"), undeclId}, {std::string("values"), Json::object({{std::string("anything"), true}})},
    }), std::string("code")), std::string("invalid-request"));

    // 5. Enable declaring extension, start helper, verify startup delivery, live edit -> restart_required,
    //    and verify active queue is not invalidated.
    NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), declId}}), std::string("ok")));
    auto invokeInspect = [&](const std::string &id) -> Json {
        std::vector<Async::Result<ActionResult>> replies;
        app->extensionHost()->invokeAction(id, "inspect-settings", {}, [&](Async::Result<ActionResult> r) {
            replies.push_back(std::move(r));
        });
        if (!nt::waitFor([&] { return !replies.empty(); }, 5000) || !replies.front().ok()) return {};
        return asObj(jParse(std::string(replies.front().value->message)));
    };
    const Json firstRun = invokeInspect(declId);
    NT_COMPARE(jBool(firstRun, std::string("has_settings")), true);
    NT_COMPARE(jStr(jObj(firstRun, std::string("settings")), std::string("preferred_codec")), std::string("aac"));
    NT_COMPARE(jInt(jObj(firstRun, std::string("settings")), std::string("catalogue_page_size")), 120);

    const std::int64_t queueRevBefore = jInt64(admin.request(std::string("status")), std::string("queue_revision"));
    const Json liveSet = admin.request(std::string("extension-settings-set"), {
        {std::string("extension_id"), declId},
        {std::string("values"), Json::object({{std::string("preferred_codec"), std::string("auto")}})},
    });
    NT_VERIFY(jBool(liveSet, std::string("ok")));
    NT_COMPARE(jBool(liveSet, std::string("restart_required")), true);
    NT_COMPARE(jStr(jObj(liveSet, std::string("values")), std::string("preferred_codec")), std::string("auto"));
    NT_COMPARE(jBool(admin.request(std::string("extension-settings-get"), {{std::string("extension_id"), declId}}), std::string("restart_required")), true);
    NT_COMPARE(jInt64(admin.request(std::string("status")), std::string("queue_revision")), queueRevBefore);

    // Reset while running resets effective values to defaults and keeps restart_required true.
    const Json resetLive = admin.request(std::string("extension-settings-set"), {
        {std::string("extension_id"), declId},
        {std::string("reset"), true},
    });
    NT_VERIFY(jBool(resetLive, std::string("ok")));
    NT_COMPARE(jStr(jObj(resetLive, std::string("values")), std::string("preferred_codec")), std::string("opus"));
    NT_COMPARE(jBool(jObj(resetLive, std::string("values")), std::string("prefer_high_quality")), true);
    NT_COMPARE(jBool(resetLive, std::string("restart_required")), true);

    // Restart helper: next session receives defaults and restart_required clears.
    NT_VERIFY(jBool(admin.request(std::string("extensions-disable"), {{std::string("id"), declId}}), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extension-settings-get"), {{std::string("extension_id"), declId}}), std::string("restart_required")) == false;
    }, 5000));
    NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), declId}}), std::string("ok")));
    const Json secondRun = invokeInspect(declId);
    NT_COMPARE(jStr(jObj(secondRun, std::string("settings")), std::string("preferred_codec")), std::string("opus"));
    NT_COMPARE(jBool(jObj(secondRun, std::string("settings")), std::string("prefer_high_quality")), true);
    NT_COMPARE(jBool(admin.request(std::string("extension-settings-get"), {{std::string("extension_id"), declId}}), std::string("restart_required")), false);

    subscriber.close();
    admin.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::largeCommentPlaylistPagingAndRestartPreservation()
{

    constexpr std::size_t kIpcHardCap = 4 * 1024 * 1024;
    constexpr std::size_t kPageCap = 2 * 1024 * 1024;
    constexpr int kCount = 36;
    constexpr std::size_t kCommentBytes = 65536;

    // Build exact 65,536-byte UTF-8 comments packed with JSON-escaped chars (", \, \n, \t)
    // so each comment expands to ~128 KiB on the wire: 36 entries stay ~2.25 MiB raw UTF-8
    // yet exceed 4.5 MiB once JSON-encoded, proving byte-budgeted paging counts encoded bytes.
    const auto makeEscaped64KiBComment = [](const std::string &tag) -> std::string {
        std::string utf8 = std::string("\xe2\x99\xaa ") + tag + std::string(" \"\\\n\t");
        const std::string unit = std::string("\"\\\n\t");
        while (utf8.size() + unit.size() <= kCommentBytes) {
            utf8 += unit;
        }
        while (utf8.size() < kCommentBytes) {
            utf8.push_back('"');
        }
        return std::string(utf8);
    };

    // The revision can move while pages are read, for example when service routing
    // settles after a start. Pages of two revisions do not belong together, so the
    // reader begins again. A revision that keeps moving fails the test.
    constexpr int kMaxRevisionMoves = 3;

    const auto readAllPlaylistSummaries = [](JsonIpcClient &client, int expectedTotal,
                                             int &pageCountOut, std::int64_t &revisionOut) -> std::vector<Json> {
        std::vector<Json> out;
        int offset = 0;
        int moves = 0;
        pageCountOut = 0;
        revisionOut = -1;
        while (true) {
            const Json args = offset == 0
                ? Json::object()
                : Json::object({{std::string("offset"), offset}, {std::string("limit"), 0}});
            const Json rep = client.request(std::string("playlists-list"), args, 15000);
            if (!jBool(rep, std::string("ok"))) return {};
            const std::size_t wireBytes = client.lastReplyBytes();
            if (wireBytes <= 0 || wireBytes > kPageCap || wireBytes >= kIpcHardCap) return {};
            const std::int64_t rev = jInt64(rep, std::string("revision"), -1);
            if (revisionOut >= 0 && rev != revisionOut) {
                if (rev < revisionOut || ++moves > kMaxRevisionMoves) return {};
                out.clear();
                offset = 0;
                pageCountOut = 0;
                revisionOut = -1;
                continue;
            }
            revisionOut = rev;
            if (jInt(rep, std::string("offset"), -1) != offset) return {};
            if (jInt(rep, std::string("total_count"), -1) != expectedTotal) return {};
            const Json batch = jArr(rep, std::string("playlists"));
            if (batch.empty() && jBool(rep, std::string("has_more"))) return {};
            for (const Json &v : batch) out.push_back(asObj(v));
            ++pageCountOut;
            offset += static_cast<int>(batch.size());
            if (!jBool(rep, std::string("has_more"))) break;
            if (pageCountOut > expectedTotal + 1) return {};
        }
        return out;
    };

    const auto readAllPlaylistTracks = [](JsonIpcClient &client, const Json &target,
                                          int expectedTotal, int &pageCountOut,
                                          std::int64_t &revisionOut, std::string &basisOut,
                                          Json &playlistOut) -> std::vector<Json> {
        std::vector<Json> out;
        int offset = 0;
        int moves = 0;
        pageCountOut = 0;
        revisionOut = -1;
        basisOut.clear();
        playlistOut = {};
        while (true) {
            Json args = target;
            args[std::string("offset")] = offset;
            args[std::string("limit")] = 0;
            const Json rep = client.request(std::string("playlist-tracks"), args, 15000);
            if (!jBool(rep, std::string("ok"))) return {};
            const std::size_t wireBytes = client.lastReplyBytes();
            if (wireBytes <= 0 || wireBytes > kPageCap || wireBytes >= kIpcHardCap) return {};
            const std::int64_t rev = jInt64(rep, std::string("revision"), -1);
            const std::string basis = jStr(rep, std::string("playlist_basis"));
            const Json plObj = jObj(rep, std::string("playlist"));
            if (basis.size() != 64) return {};
            if (revisionOut >= 0 && rev != revisionOut) {
                if (rev < revisionOut || ++moves > kMaxRevisionMoves) return {};
                out.clear();
                offset = 0;
                pageCountOut = 0;
                revisionOut = -1;
                continue;
            }
            if (revisionOut < 0) {
                revisionOut = rev;
                basisOut = basis;
                playlistOut = plObj;
            } else {
                if (basis != basisOut) return {};
                if (jInt64(plObj, std::string("id"), -1) != jInt64(playlistOut, std::string("id"), -2)) return {};
                if (jStr(plObj, std::string("core_id")) != jStr(playlistOut, std::string("core_id"))) return {};
            }
            if (jInt(rep, std::string("offset"), -1) != offset) return {};
            if (jInt(rep, std::string("total_count"), -1) != expectedTotal) return {};
            const Json batch = jArr(rep, std::string("items"));
            if (batch.empty() && jBool(rep, std::string("has_more"))) return {};
            for (const Json &v : batch) out.push_back(asObj(v));
            ++pageCountOut;
            offset += static_cast<int>(batch.size());
            if (!jBool(rep, std::string("has_more"))) break;
            if (pageCountOut > expectedTotal + 1) return {};
        }
        return out;
    };

    // 1. Core generation: 36 playlists and 36 tracks with 64 KiB JSON-escaped comments.
    {
        RuntimeFixture fx;
        NT_VERIFY2(fx.seedSlice2Core(), "Failed to seed isolated Core generation profile");
        NT_VERIFY(fx.start());

        JsonIpcClient c;
        NT_VERIFY(c.connectTo(fx.socketPath));
        const Json hello = c.request(std::string("hello"), {
            {std::string("client_id"), std::string("large-comments-core")},
            {std::string("access_tier"), std::string("admin")},
        });
        NT_VERIFY(jBool(hello, std::string("ok")));
        const std::string generation = jStr(hello, std::string("generation"));
        NT_VERIFY(!generation.empty());

        NT_VERIFY(jBool(c.request(std::string("library-scan-start")), std::string("ok")));
        NT_VERIFY2(nt::waitFor([&] {
            const Json st = c.request(std::string("library-scan-status"));
            return jBool(st, std::string("ok"))
                && !jBool(st, std::string("running"))
                && jVal(st, std::string("last_outcome")).is_object();
        }, 15000), "Core scan did not finish in time");

        std::unordered_map<std::string, std::string> expectedPlaylistComments;
        std::unordered_map<std::string, std::int64_t> expectedPlaylistIds;
        std::string primaryCoreId;
        Json repeatedPaths = Json::array();
        for (int i = 0; i < kCount; ++i) repeatedPaths.push_back(fx.track1Path);

        for (int i = 0; i < kCount; ++i) {
            const std::string comment = makeEscaped64KiBComment(std::string("core-pl-") + std::to_string(i));
            NT_COMPARE(comment.size(), kCommentBytes);
            Json createArgs = Json::object({
                {std::string("name"), ("Large Core " + padZero2(i))},
                {std::string("comment"), comment},
            });
            if (i == 0) createArgs[std::string("paths")] = repeatedPaths;
            const Json created = c.request(std::string("playlist-create"), createArgs, 15000);
            NT_VERIFY2(jBool(created, std::string("ok")), std::string(jDump(created)).c_str());
            const std::string coreId = jStr(created, std::string("core_id"));
            NT_VERIFY(!coreId.empty());
            expectedPlaylistComments[coreId] = comment;
            if (i == 0) primaryCoreId = coreId;
        }

        // Read initial items (no item comments yet) and populate each with a unique 64 KiB escaped comment.
        int initPages = 0;
        std::int64_t initRev = -1;
        std::string initBasis;
        Json initPl = Json::object();
        const std::vector<Json> initialItems = readAllPlaylistTracks(
            c, Json::object({{std::string("core_id"), primaryCoreId}}), kCount, initPages, initRev, initBasis, initPl);
        NT_COMPARE(initialItems.size(), kCount);

        std::vector<std::string> expectedOccOrder;
        std::unordered_map<std::string, std::string> expectedItemComments;
        for (int i = 0; i < kCount; ++i) {
            const std::string occId = jStr(initialItems.at(i), std::string("occurrence_id"));
            NT_VERIFY(!occId.empty());
            const std::string comment = makeEscaped64KiBComment(std::string("core-item-") + std::to_string(i));
            NT_COMPARE(comment.size(), kCommentBytes);
            const Json edited = c.request(std::string("playlist-edit-comment"), {
                {std::string("core_id"), primaryCoreId},
                {std::string("occurrence_id"), occId},
                {std::string("comment"), comment},
            }, 15000);
            NT_VERIFY2(jBool(edited, std::string("ok")), std::string(jDump(edited)).c_str());
            expectedOccOrder.push_back(occId);
            expectedItemComments[occId] = comment;
        }

        // Verify playlists-list pages cleanly under the 4 MiB IPC cap with zero data loss.
        int listPages = 0;
        std::int64_t listRev = -1;
        const std::vector<Json> summaries = readAllPlaylistSummaries(c, kCount, listPages, listRev);
        NT_COMPARE(summaries.size(), kCount);
        NT_VERIFY2(listPages >= 3, std::string(("expected >=3 pages, got " + std::to_string(listPages))).c_str());
        std::unordered_set<std::string> seenCoreIds;
        for (const Json &pl : summaries) {
            const std::string cid = jStr(pl, std::string("core_id"));
            NT_VERIFY(expectedPlaylistComments.contains(cid));
            NT_VERIFY(!seenCoreIds.contains(cid));
            seenCoreIds.insert(cid);
            expectedPlaylistIds[cid] = jInt64(pl, std::string("id"), 0);
            NT_VERIFY(jInt64(pl, std::string("id"), 0) > 0);
            NT_COMPARE(jStr(pl, std::string("comment")), mapVal(expectedPlaylistComments, cid));
        }

        // Verify playlist-tracks pages cleanly under the 4 MiB IPC cap and preserves playlist_basis.
        int trackPages = 0;
        std::int64_t trackRev = -1;
        std::string trackBasis;
        Json trackPlSummary = Json::object();
        const std::vector<Json> items = readAllPlaylistTracks(
            c, Json::object({{std::string("core_id"), primaryCoreId}}), kCount, trackPages, trackRev, trackBasis, trackPlSummary);
        NT_COMPARE(items.size(), kCount);
        NT_VERIFY2(trackPages >= 3, std::string(("expected >=3 pages, got " + std::to_string(trackPages))).c_str());
        NT_COMPARE(jStr(trackPlSummary, std::string("comment")),
                 mapVal(expectedPlaylistComments, primaryCoreId));
        for (int i = 0; i < kCount; ++i) {
            const std::string occId = jStr(items.at(i), std::string("occurrence_id"));
            NT_COMPARE(occId, expectedOccOrder.at(i));
            NT_COMPARE(jInt(items.at(i), std::string("ordinal"), -1), i);
            NT_COMPARE(jStr(items.at(i), std::string("comment")),
                     mapVal(expectedItemComments, occId));
        }

        // Guarded reorder across page boundaries using the multi-page basis and revision.
        std::vector<std::string> movedOrder = expectedOccOrder;
        std::swap(movedOrder[0], movedOrder[kCount - 1]);
        Json movedArr = Json::array();
        for (const std::string &occ : movedOrder) movedArr.push_back(occ);
        const Json moved = c.request(std::string("playlist-move-items"), {
            {std::string("core_id"), primaryCoreId},
            {std::string("expected_playlist_revision"), trackRev},
            {std::string("playlist_basis"), trackBasis},
            {std::string("store_generation"), generation},
            {std::string("occurrence_ids"), movedArr},
        }, 15000);
        NT_VERIFY2(jBool(moved, std::string("ok")), std::string(jDump(moved)).c_str());

        // Confirm IPC limits stayed at 4 MiB and zero clients were evicted.
        const Json diag = c.request(std::string("ipc-diagnostics"));
        NT_VERIFY(jBool(diag, std::string("ok")));
        const Json ipcDiag = jObj(diag, std::string("ipc"));
        const Json lim = jObj(ipcDiag, std::string("limits"));
        NT_COMPARE(jInt64(lim, std::string("max_outbound_bytes")), static_cast<std::int64_t>(kIpcHardCap));
        NT_COMPARE(jInt64(lim, std::string("max_ready_reply_bytes")), static_cast<std::int64_t>(kIpcHardCap));
        NT_COMPARE(jInt64(ipcDiag, std::string("evicted_slow_clients")), std::int64_t{0});

        c.close();
        fx.stop();

        // Restart runtime on the same isolated profile and verify complete byte-exact preservation.
        NT_VERIFY(fx.start());
        JsonIpcClient c2;
        NT_VERIFY(c2.connectTo(fx.socketPath));
        NT_VERIFY(jBool(c2.request(std::string("hello"), {
            {std::string("client_id"), std::string("large-comments-core-restart")},
            {std::string("access_tier"), std::string("admin")},
        }), std::string("ok")));

        int restartListPages = 0;
        std::int64_t restartListRev = -1;
        const std::vector<Json> restartSummaries = readAllPlaylistSummaries(
            c2, kCount, restartListPages, restartListRev);
        NT_COMPARE(restartSummaries.size(), kCount);
        NT_VERIFY(restartListPages >= 3);
        for (const Json &pl : restartSummaries) {
            const std::string cid = jStr(pl, std::string("core_id"));
            NT_VERIFY(expectedPlaylistComments.contains(cid));
            NT_COMPARE(jInt64(pl, std::string("id"), 0), jVal(expectedPlaylistIds, cid));
            NT_COMPARE(jStr(pl, std::string("comment")), mapVal(expectedPlaylistComments, cid));
        }

        int restartTrackPages = 0;
        std::int64_t restartTrackRev = -1;
        std::string restartBasis;
        Json restartPlSummary = Json::object();
        const std::vector<Json> restartItems = readAllPlaylistTracks(
            c2, {{std::string("core_id"), primaryCoreId}}, kCount, restartTrackPages, restartTrackRev,
            restartBasis, restartPlSummary);
        NT_COMPARE(restartItems.size(), kCount);
        NT_VERIFY(restartTrackPages >= 3);
        NT_COMPARE(jStr(restartPlSummary, std::string("comment")),
                 mapVal(expectedPlaylistComments, primaryCoreId));
        for (int i = 0; i < kCount; ++i) {
            const std::string occId = jStr(restartItems.at(i), std::string("occurrence_id"));
            NT_COMPARE(occId, movedOrder.at(i));
            NT_COMPARE(jInt(restartItems.at(i), std::string("ordinal"), -1), i);
            NT_COMPARE(jStr(restartItems.at(i), std::string("comment")),
                     mapVal(expectedItemComments, occId));
        }

        const Json diagAfter = c2.request(std::string("ipc-diagnostics"));
        NT_VERIFY(jBool(diagAfter, std::string("ok")));
        NT_COMPARE(jInt64(jObj(diagAfter, std::string("ipc")), std::string("evicted_slow_clients")), std::int64_t{0});
        c2.close();
        fx.stop();
    }

    // 2. Legacy SQLite playlists: verify bounded paging and restart preservation as well.
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        std::int64_t primaryId = 0;
        std::unordered_map<std::int64_t, std::string> expectedLegacyPlComments;
        std::vector<std::int64_t> expectedLegacyItemIds;
        std::unordered_map<std::int64_t, std::string> expectedLegacyItemComments;
        {
            PlaylistDatabase playlists("ipc-large-comments-legacy");
            NT_VERIFY(playlists.open(joinPath(fx.dataDir, std::string("playlists.sqlite"))));
            for (int i = 0; i < kCount; ++i) {
                const std::string comment = makeEscaped64KiBComment(std::string("legacy-pl-") + std::to_string(i));
                const std::int64_t pid = playlists.createPlaylist(
                    ("Large Legacy " + padZero2(i)), comment);
                NT_VERIFY(pid > 0);
                expectedLegacyPlComments[pid] = comment;
                if (i == 0) {
                    primaryId = pid;
                    std::vector<PlaylistItem> seedItems;
                    seedItems.reserve(kCount);
                    for (int j = 0; j < kCount; ++j) {
                        PlaylistItem item;
                        item.trackPath = fx.track1Path;
                        item.comment = makeEscaped64KiBComment(std::string("legacy-item-") + std::to_string(j));
                        seedItems.push_back(item);
                    }
                    const std::vector<std::int64_t> savedIds = playlists.appendItems(pid, seedItems);
                    NT_COMPARE(savedIds.size(), static_cast<std::size_t>(kCount));
                    for (int j = 0; j < kCount; ++j) {
                        expectedLegacyItemIds.push_back(savedIds.at(j));
                        expectedLegacyItemComments[savedIds.at(j)] = std::string(seedItems.at(j).comment);
                    }
                }
            }
        }

        NT_VERIFY(fx.start());
        for (int pass = 0; pass < 2; ++pass) {
            if (pass == 1) {
                fx.stop();
                NT_VERIFY(fx.start());
            }
            JsonIpcClient c;
            NT_VERIFY(c.connectTo(fx.socketPath));
            NT_VERIFY(jBool(c.request(std::string("hello"), {
                {std::string("client_id"), ("large-comments-legacy-" + std::to_string(pass))},
                {std::string("access_tier"), std::string("admin")},
            }), std::string("ok")));

            int listPages = 0;
            std::int64_t listRev = -1;
            const std::vector<Json> summaries = readAllPlaylistSummaries(c, kCount, listPages, listRev);
            NT_COMPARE(summaries.size(), kCount);
            NT_VERIFY(listPages >= 3);
            for (const Json &pl : summaries) {
                const std::int64_t pid = jInt64(pl, std::string("id"), 0);
                NT_VERIFY(expectedLegacyPlComments.contains(pid));
                NT_COMPARE(jStr(pl, std::string("comment")),
                         jVal(expectedLegacyPlComments, pid));
            }

            int trackPages = 0;
            std::int64_t trackRev = -1;
            std::string basis;
            Json plSummary = Json::object();
            const std::vector<Json> items = readAllPlaylistTracks(
                c, {{std::string("id"), primaryId}}, kCount, trackPages, trackRev, basis, plSummary);
            NT_COMPARE(items.size(), kCount);
            NT_VERIFY(trackPages >= 3);
            NT_COMPARE(jStr(plSummary, std::string("comment")),
                     jVal(expectedLegacyPlComments, primaryId));
            for (int i = 0; i < kCount; ++i) {
                const std::int64_t itemId = jInt64(items.at(i), std::string("item_id"), 0);
                NT_COMPARE(itemId, expectedLegacyItemIds.at(i));
                NT_COMPARE(jStr(items.at(i), std::string("comment")),
                         jVal(expectedLegacyItemComments, itemId));
            }

            const Json diag = c.request(std::string("ipc-diagnostics"));
            NT_VERIFY(jBool(diag, std::string("ok")));
            NT_COMPARE(jInt64(jObj(diag, std::string("ipc")), std::string("evicted_slow_clients")), std::int64_t{0});
            c.close();
        }
        fx.stop();
    }
}

void RuntimeIpcV2Test::idleMemoryTrimDisarmsWhenIdleAndPreservesBrowseAndSearch()
{
    using muzaiten::projections::CatalogueSnapshot;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(true));
    fx.selectEndpoint();

    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto priorIdle = getEnvVal("MZT_RUNTIME_IDLE_TRIM_MS");
    const auto restoreEnv = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
        if (priorIdle.isNull()) ::unsetenv("MZT_RUNTIME_IDLE_TRIM_MS");
        else setEnvStr("MZT_RUNTIME_IDLE_TRIM_MS", priorIdle);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");
    setEnvStr("MZT_RUNTIME_IDLE_TRIM_MS", "60");

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    auto *app = runtime.inlineRuntime();
    NT_VERIFY(app != nullptr && app->runtimeIpcV2() != nullptr);

    // Cold idle runtime must not arm a repeating memory-trim timer before activity.
    NT_VERIFY(!app->runtimeIpcV2()->isIdleMemoryTrimTimerActiveForTest());

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello")), std::string("ok")));
    NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const auto status = client.request(std::string("library-scan-status"));
        return !jBool(status, std::string("running"))
            && jVal(status, std::string("last_outcome")).is_object();
    }, 15000));

    // Cold AlbumArtist browse publishes the shared mmap catalogue.idx projection.
    const auto artistsBefore = client.request(std::string("library-artists"), {{std::string("group_mode"), std::string("album_artist")}});
    NT_VERIFY(jBool(artistsBefore, std::string("ok")));
    NT_COMPARE(jInt(artistsBefore, std::string("total_count")), 2);

    const std::string indexPath = joinPath(fx.stateRoot, ("cache/projections/catalogue-" + fx.coreGeneration + ".idx"));
    NT_VERIFY(nt::waitFor([&] {
        const auto snap = CatalogueSnapshot::open(indexPath);
        return snap && snap->hasBrowseSection() && snap->trackCount() == 4;
    }, 15000));

    // Exercise non-default TrackArtist browse and SearchWorker, which arm single-shot idle trim.
    const auto trackArtists = client.request(std::string("library-artists"), {{std::string("group_mode"), std::string("track_artist")}});
    NT_VERIFY(jBool(trackArtists, std::string("ok")));
    NT_COMPARE(jInt(trackArtists, std::string("total_count")), 2);

    const auto searchBefore = client.request(std::string("search-query"), {{std::string("query"), std::string("Aurora")}, {std::string("limit"), 10}});
    NT_VERIFY(jBool(searchBefore, std::string("ok")));
    NT_COMPARE(jInt(searchBefore, std::string("total_matches")), 1);
    NT_VERIFY(app->runtimeIpcV2()->isIdleMemoryTrimTimerActiveForTest());

    // Single-shot trim fires after the idle delay and disarms cleanly.
    NT_TRY_VERIFY_WITH_TIMEOUT(!app->runtimeIpcV2()->isIdleMemoryTrimTimerActiveForTest(), 5000);
    NT_WAIT(100);
    NT_VERIFY(!app->runtimeIpcV2()->isIdleMemoryTrimTimerActiveForTest());

    // Post-idle browse and search remain intact with identical results.
    const auto artistsAfter = client.request(std::string("library-artists"), {{std::string("group_mode"), std::string("album_artist")}});
    NT_VERIFY(jBool(artistsAfter, std::string("ok")));
    NT_COMPARE(jInt(artistsAfter, std::string("total_count")), 2);
    NT_COMPARE(jDump(jVal(artistsAfter, std::string("artists"))), jDump(Json(jVal(artistsBefore, std::string("artists")))));

    const auto albumsAfter = client.request(std::string("library-albums"), {{std::string("group_mode"), std::string("album_artist")}});
    NT_VERIFY(jBool(albumsAfter, std::string("ok")));
    NT_COMPARE(jInt(albumsAfter, std::string("total_count")), 2);

    const auto tracksAfter = client.request(std::string("library-tracks"), {{std::string("group_mode"), std::string("album_artist")}});
    NT_VERIFY(jBool(tracksAfter, std::string("ok")));
    NT_COMPARE(jInt(tracksAfter, std::string("total_count")), 4);

    const auto searchAfter = client.request(std::string("search-query"), {{std::string("query"), std::string("Aurora")}, {std::string("limit"), 10}});
    NT_VERIFY(jBool(searchAfter, std::string("ok")));
    NT_COMPARE(jInt(searchAfter, std::string("total_matches")), 1);

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::scrobbleThresholdIpcAndPersistence()
{

    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    NT_VERIFY(fx.start());

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    const Json hello = admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("threshold-admin")},
        {std::string("access_tier"), std::string("admin")},
    });
    NT_VERIFY(jBool(hello, std::string("ok")));
    NT_VERIFY(jArrContains(jArr(hello, std::string("v2_capabilities")), std::string("scrobble-threshold")));

    JsonIpcClient semantic;
    NT_VERIFY(semantic.connectTo(fx.socketPath));
    NT_VERIFY(jBool(semantic.request(std::string("hello"), {
        {std::string("client_id"), std::string("threshold-semantic")},
        {std::string("access_tier"), std::string("semantic")},
    }), std::string("ok")));

    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("scrobble")})},
    }), std::string("ok")));

    // 1. Default policy is 50% / 240s.
    const Json st0 = admin.request(std::string("scrobblers-status"));
    NT_VERIFY(jBool(st0, std::string("ok")));
    NT_COMPARE(jInt(st0, std::string("scrobble_percent")), 50);
    NT_COMPARE(jInt(st0, std::string("scrobble_min_secs")), 240);

    // 2. Non-admin client is refused (administrative command).
    const Json denied = semantic.request(std::string("scrobblers-set-threshold"), {
        {std::string("scrobble_percent"), 75},
        {std::string("scrobble_min_secs"), 120},
    });
    NT_COMPARE(jBool(denied, std::string("ok")), false);
    NT_VERIFY(!jStr(denied, std::string("error")).empty());

    // 3. Invalid arguments (missing, non-integral, wrong type, out-of-range) are rejected.
    subscriber.clearEvents();
    const std::vector<Json> invalidRequests = {
        Json::object(),
        Json::object({{"scrobble_percent", 50}}),
        Json::object({{"scrobble_min_secs", 240}}),
        Json::object({{"scrobble_percent", 0}, {"scrobble_min_secs", 240}}),
        Json::object({{"scrobble_percent", -1}, {"scrobble_min_secs", 240}}),
        Json::object({{"scrobble_percent", 101}, {"scrobble_min_secs", 240}}),
        Json::object({{"scrobble_percent", 50}, {"scrobble_min_secs", 0}}),
        Json::object({{"scrobble_percent", 50}, {"scrobble_min_secs", -5}}),
        Json::object({{"scrobble_percent", 50}, {"scrobble_min_secs", 3601}}),
        Json::object({{"scrobble_percent", 50.5}, {"scrobble_min_secs", 240}}),
        Json::object({{"scrobble_percent", 50}, {"scrobble_min_secs", 240.25}}),
        Json::object({{"scrobble_percent", std::string("50")}, {"scrobble_min_secs", 240}}),
        Json::object({{"scrobble_percent", true}, {"scrobble_min_secs", 240}}),
    };
    for (const Json &bad : invalidRequests) {
        const Json rep = admin.request(std::string("scrobblers-set-threshold"), bad);
        NT_COMPARE(jBool(rep, std::string("ok")), false);
        NT_COMPARE(jStr(rep, std::string("code")), std::string("invalid-request"));
        NT_VERIFY(!jStr(rep, std::string("error")).contains(std::string("\xE2\x80\x94")));
    }
    const Json stAfterBad = admin.request(std::string("scrobblers-status"));
    NT_COMPARE(jInt(stAfterBad, std::string("scrobble_percent")), 50);
    NT_COMPARE(jInt(stAfterBad, std::string("scrobble_min_secs")), 240);
    NT_VERIFY(subscriber.events().empty());

    // 4. Valid edit persists atomically, echoes values, updates status, and publishes domain event.
    const Json setRep = admin.request(std::string("scrobblers-set-threshold"), {
        {std::string("scrobble_percent"), 75},
        {std::string("scrobble_min_secs"), 120},
    });
    NT_VERIFY2(jBool(setRep, std::string("ok")),
             std::string(jDump(setRep)).c_str());
    NT_COMPARE(jInt(setRep, std::string("scrobble_percent")), 75);
    NT_COMPARE(jInt(setRep, std::string("scrobble_min_secs")), 120);
    NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
        return jStr(ev, std::string("domain")) == std::string("scrobble")
            && jInt(ev, std::string("scrobble_percent")) == 75
            && jInt(ev, std::string("scrobble_min_secs")) == 120;
    }));
    const Json st1 = admin.request(std::string("scrobblers-status"));
    NT_COMPARE(jInt(st1, std::string("scrobble_percent")), 75);
    NT_COMPARE(jInt(st1, std::string("scrobble_min_secs")), 120);

    // 5. Persistence failure reports storage-error without mutating live status or emitting events.
    subscriber.clearEvents();
    {
        auto lockDb = muzaiten::native::SqliteDb::open(std::filesystem::path(joinPath(fx.dataDir, std::string("library.sqlite"))));
        NT_VERIFY(lockDb.has_value());
        auto lockRes = lockDb->exec("BEGIN EXCLUSIVE");
        NT_VERIFY2(lockRes.has_value(), lockRes.error().c_str());

        const Json failedRep = admin.request(std::string("scrobblers-set-threshold"), {
            {std::string("scrobble_percent"), 30},
            {std::string("scrobble_min_secs"), 60},
        }, 12000);
        NT_COMPARE(jBool(failedRep, std::string("ok")), false);
        NT_COMPARE(jStr(failedRep, std::string("code")), std::string("storage-error"));
        NT_VERIFY(!jStr(failedRep, std::string("error")).contains(std::string("\xE2\x80\x94")));

        NT_VERIFY(lockDb->exec("ROLLBACK").has_value());
    }
    const Json stAfterFail = admin.request(std::string("scrobblers-status"));
    NT_COMPARE(jInt(stAfterFail, std::string("scrobble_percent")), 75);
    NT_COMPARE(jInt(stAfterFail, std::string("scrobble_min_secs")), 120);
    NT_VERIFY(subscriber.events().empty());

    // 6. Restart runtime on same isolated profile: persisted values survive cleanly.
    admin.close();
    semantic.close();
    subscriber.close();
    fx.stop();

    NT_VERIFY(fx.start());
    JsonIpcClient afterRestart;
    NT_VERIFY(afterRestart.connectTo(fx.socketPath));
    NT_VERIFY(jBool(afterRestart.request(std::string("hello"), {
        {std::string("client_id"), std::string("threshold-after-restart")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    const Json stRestart = afterRestart.request(std::string("scrobblers-status"));
    NT_VERIFY(jBool(stRestart, std::string("ok")));
    NT_COMPARE(jInt(stRestart, std::string("scrobble_percent")), 75);
    NT_COMPARE(jInt(stRestart, std::string("scrobble_min_secs")), 120);

    // Boundaries 1/1 and 100/3600 succeed after recovery.
    const Json minRep = afterRestart.request(std::string("scrobblers-set-threshold"), {
        {std::string("scrobble_percent"), 1},
        {std::string("scrobble_min_secs"), 1},
    });
    NT_VERIFY(jBool(minRep, std::string("ok")));
    NT_COMPARE(jInt(minRep, std::string("scrobble_percent")), 1);
    NT_COMPARE(jInt(minRep, std::string("scrobble_min_secs")), 1);

    const Json maxRep = afterRestart.request(std::string("scrobblers-set-threshold"), {
        {std::string("scrobble_percent"), 100},
        {std::string("scrobble_min_secs"), 3600},
    });
    NT_VERIFY(jBool(maxRep, std::string("ok")));
    NT_COMPARE(jInt(maxRep, std::string("scrobble_percent")), 100);
    NT_COMPARE(jInt(maxRep, std::string("scrobble_min_secs")), 3600);

    afterRestart.close();
    fx.stop();
}

void RuntimeIpcV2Test::observedPlaylistsReadEnrichesArtworkWithAccountIsolation()
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;

    const std::string python = findExecStr(std::string("python3"));
    if (python.empty()) NT_SKIP("python3 is not available");

    RuntimeFixture fx;
    NT_VERIFY2(fx.seedCore(/*publishSelection=*/true), "Failed to seed Core profile");
    NT_VERIFY(fx.corePath.has_value());
    fx.selectEndpoint();

    const std::string extId = std::string("org.example.obsart");
    const std::string extDir = joinPath(fx.stateRoot, std::string("data/extensions"));
    NT_VERIFY(mkpath(extDir));
    const std::string helperPath = joinPath(extDir, std::string("obsart-helper.py"));
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/env python3
import json, sys

seq = 0
pending = {}
context = {}

def send(kind, **fields):
    print(json.dumps(dict(v=1, type=kind, **fields)), flush=True)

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
             extension={"id": "org.example.obsart", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-obs", "name": "Obs Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "resource.fetch"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        if method == "shutdown":
            send("reply", id=msg["id"], result={})
            break
        send("reply", id=msg["id"], error=dict(context, code="unknown_method"))
)PY");
        NT_COMPARE(py.write(script), script.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Fixture Observed Artwork")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("resource.fetch")})},
            {std::string("services"), Json::array({std::string("obsvc")})},
            {std::string("service_items"), Json::object({
                {std::string("track"), Json::object({
                    {std::string("service"), std::string("obsvc")},
                    {std::string("item"), std::string("track")},
                    {std::string("playable"), true},
                })},
            })},
            {std::string("destinations"), Json::array({Json::object({
                {std::string("id"), std::string("home")},
                {std::string("label"), std::string("Home")},
            })})},
        };
        LocalFile mf(joinPath(extDir, extId + std::string(".extension.json")));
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
    NT_VERIFY(app != nullptr && app->m_catalogueOwner != nullptr);

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("obs-art-admin")},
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

    const auto routeEntry = app->serviceRouting()->extension(extId);
    NT_VERIFY(routeEntry.has_value());
    const std::string connId = std::string(routeEntry->activeConnectionId);
    const std::string accountPin = std::string(routeEntry->activeAccountId);
    NT_VERIFY(!connId.empty() && !accountPin.empty());

    // Seed Core recording + listing + ops_observation_identity so ObservedArtwork::capture creates a receipt.
    const std::string recId = TypeId::mint("recording").format();
    const std::string listingId = TypeId::mint("listing").format();
    const std::string linkId = TypeId::mint("link").format();
    std::string origin;
    {
        auto core = CoreStore::open(*fx.corePath);
        NT_VERIFY(core.has_value());
        auto install = core->installation();
        NT_VERIFY(install.has_value());
        origin = std::string(install->writerOrigin);
    }
    const auto submitCore = [&](const std::string &cmdId, auto payload) {
        std::optional<CoreResult<CoreCommandOutcome>> out;
        const auto req = app->m_catalogueOwner->submit(
            app->aliveToken(), muzaiten::domain::CoreCommand{cmdId, std::move(payload), {}},
            [&](CoreResult<CoreCommandOutcome> res) { out.emplace(std::move(res)); });
        NT_VERIFY2(req.has_value(), req.error().detail.c_str());
        NT_VERIFY(nt::waitFor([&] { return out.has_value(); }, 5000));
        NT_VERIFY2(out->has_value(), out->error().detail.c_str());
    };
    {
        auto rec = object();
        setMember(rec, "id", stringValue(recId));
        auto listing = object();
        setMember(listing, "id", stringValue(listingId));
        setMember(listing, "scope", stringValue("account"));
        setMember(listing, "service", stringValue("obsvc"));
        setMember(listing, "key", stringValue("trk-receipt"));
        auto link = object();
        setMember(link, "id", stringValue(linkId));
        setMember(link, "origin", stringValue(origin));
        setMember(link, "relation", stringValue("listing-of"));
        setMember(link, "from", stringValue(listingId));
        setMember(link, "to", stringValue(recId));
        setMember(link, "state", stringValue("accepted"));
        setMember(link, "at", Value{std::uint64_t{1}});
        setMember(link, "supersedes", Value{Value::Array{}});
        AdmitCatalogue batch;
        batch.carrier = Carrier::Mhm;
        batch.records = {
            {RecordKind::Recording, encodeRecord(rec)},
            {RecordKind::Listing, encodeRecord(listing)},
            {RecordKind::Link, encodeRecord(link)},
        };
        submitCore(std::string("obs-art-seed"), std::move(batch));
    }
    {
        detail::Database writer(fx.corePath->filePath(), true);
        detail::write(writer,
                      "INSERT INTO ops_observation_identity VALUES(1,?,?,'obsvc','track','trk-receipt','listing',?)",
                      extId, accountPin, listingId);
    }

    const std::string receiptSha = std::string(64, 'a');
    const std::string privSha = std::string(64, 'b');
    const std::string pubSha = std::string(64, 'c');

    const std::string receiptUri = std::string(MediaRef{extId, "trk-receipt"}.toUri());
    const std::string cacheUri = std::string(MediaRef{extId, "trk-cache"}.toUri());
    const std::string pubUri = std::string(MediaRef{extId, "trk-pub"}.toUri());

    AppCore::CachedExtensionTrackMeta privMeta;
    privMeta.artworkRef = "priv-obs-ref";
    privMeta.artworkSha256 = privSha;
    privMeta.listingId = "listing_priv_cache";
    privMeta.recordingId = "recording_priv_cache";
    privMeta.releaseId = "release_priv_cache";
    app->m_extensionTrackMetaCache.insert_or_assign(
        "ext-owner|1|" + extId + "|" + connId + "|" + cacheUri, privMeta);

    AppCore::CachedExtensionTrackMeta pubMeta;
    pubMeta.artworkRef = "pub-obs-ref";
    pubMeta.artworkSha256 = pubSha;
    pubMeta.listingId = "listing_pub_obs";
    pubMeta.recordingId = "recording_pub_obs";
    pubMeta.releaseId = "release_pub_obs";
    app->m_extensionTrackMetaCache.insert_or_assign(
        "ext-owner|0|" + extId + "||" + pubUri, pubMeta);

    const Json observation{
        {std::string("kind"), std::string("item")},
        {std::string("collection_kind"), std::string("finite")},
        {std::string("ordering"), std::string("saved")},
        {std::string("account_pin"), accountPin},
        {std::string("session"), Json::object({
            {std::string("extension_id"), extId},
            {std::string("connection_id"), connId},
            {std::string("connection_generation"), 1},
            {std::string("process_generation"), 1},
        })},
        {std::string("item"), Json::object({
            {std::string("kind"), std::string("playlist")},
            {std::string("title"), std::string("Observed Art List")},
            {std::string("source"), Json::object({{std::string("service"), std::string("obsvc")}, {std::string("item"), std::string("playlist")}, {std::string("key"), std::string("PL1")}})},
        })},
        {std::string("total_count"), 3},
        {std::string("has_more"), false},
        {std::string("items"), Json::array({
            Json::object({
                {std::string("kind"), std::string("track")},
                {std::string("title"), std::string("Receipt Row")},
                {std::string("occurrence_key"), std::string("occ-0")},
                {std::string("source"), Json::object({{std::string("service"), std::string("obsvc")}, {std::string("item"), std::string("track")}, {std::string("key"), std::string("trk-receipt")}, {std::string("scope"), std::string("account")}})},
                {std::string("listing"), Json::object({{std::string("service"), std::string("obsvc")}, {std::string("item"), std::string("track")}, {std::string("key"), std::string("trk-receipt")}, {std::string("scope"), std::string("account")}})},
                {std::string("artwork"), Json::object({{std::string("sha256"), receiptSha}})},
            }),
            Json::object({
                {std::string("kind"), std::string("track")},
                {std::string("title"), std::string("Private Cache Row")},
                {std::string("occurrence_key"), std::string("occ-1")},
                {std::string("source"), Json::object({{std::string("service"), std::string("obsvc")}, {std::string("item"), std::string("track")}, {std::string("key"), std::string("trk-cache")}, {std::string("scope"), std::string("account")}})},
                {std::string("listing"), Json::object({{std::string("service"), std::string("obsvc")}, {std::string("item"), std::string("track")}, {std::string("key"), std::string("trk-cache")}, {std::string("scope"), std::string("account")}})},
            }),
            Json::object({
                {std::string("kind"), std::string("track")},
                {std::string("title"), std::string("Public Row")},
                {std::string("occurrence_key"), std::string("occ-2")},
                {std::string("source"), Json::object({{std::string("service"), std::string("obsvc")}, {std::string("item"), std::string("track")}, {std::string("key"), std::string("trk-pub")}, {std::string("scope"), std::string("public")}})},
                {std::string("listing"), Json::object({{std::string("service"), std::string("obsvc")}, {std::string("item"), std::string("track")}, {std::string("key"), std::string("trk-pub")}, {std::string("scope"), std::string("public")}})},
            }),
        })},
    };
    std::string obsErr;
    const ObservedPlaylists obsStore(app->m_stores.profile());
    const auto saved = obsStore.observe(
        observation, &obsErr);
    NT_VERIFY2(!saved.empty(), obsErr.c_str());
    const std::string obsId = jStr(saved, "id");
    NT_VERIFY(!obsId.empty());

    // Matching signed-in account: private cache row + receipt row + public row all enrich properly.
    const Json readSignedIn = admin.request(std::string("observed-playlists"), {
        {std::string("action"), std::string("read")},
        {std::string("id"), obsId},
    });
    NT_VERIFY(jBool(readSignedIn, std::string("ok")));
    const Json itemsIn = jArr(readSignedIn, std::string("items"));
    NT_COMPARE(itemsIn.size(), 3);

    const Json r0 = asObj(itemsIn.at(0));
    NT_COMPARE(jStr(r0, std::string("path")), receiptUri);
    NT_COMPARE(jStr(r0, std::string("extension_id")), extId);
    NT_COMPARE(jStr(r0, std::string("extension_connection_id")), connId);
    NT_COMPARE(jStr(r0, std::string("recording_id")), std::string(recId));
    NT_COMPARE(jStr(r0, std::string("listing_id")), std::string(listingId));
    NT_COMPARE(jStr(r0, std::string("extension_artwork_sha256")), receiptSha);
    NT_VERIFY(!jStr(r0, std::string("artwork_key")).empty());

    const Json r1 = asObj(itemsIn.at(1));
    Track expectedR1;
    expectedR1.path = cacheUri;
    expectedR1.extensionConnectionId = connId;
    expectedR1.extensionArtworkRef = "priv-obs-ref";
    expectedR1.extensionArtworkSha256 = privSha;
    NT_COMPARE(jStr(r1, std::string("path")), cacheUri);
    NT_COMPARE(jStr(r1, std::string("extension_id")), extId);
    NT_COMPARE(jStr(r1, std::string("extension_connection_id")), connId);
    NT_COMPARE(jStr(r1, std::string("extension_artwork_ref")), std::string("priv-obs-ref"));
    NT_COMPARE(jStr(r1, std::string("extension_artwork_sha256")), privSha);
    NT_COMPARE(jStr(r1, std::string("listing_id")), std::string("listing_priv_cache"));
    NT_COMPARE(jStr(r1, std::string("recording_id")), std::string("recording_priv_cache"));
    NT_COMPARE(jStr(r1, std::string("release_id")), std::string("release_priv_cache"));
    NT_COMPARE(jStr(r1, std::string("artwork_key")), std::string(RuntimeIpcV2::artworkKeyForTrack(expectedR1)));

    const Json r2 = asObj(itemsIn.at(2));
    NT_COMPARE(jStr(r2, std::string("path")), pubUri);
    NT_COMPARE(jStr(r2, std::string("extension_id")), extId);
    NT_VERIFY(jStr(r2, std::string("extension_connection_id")).empty());
    NT_COMPARE(jStr(r2, std::string("extension_artwork_ref")), std::string("pub-obs-ref"));
    NT_COMPARE(jStr(r2, std::string("extension_artwork_sha256")), pubSha);
    NT_COMPARE(jStr(r2, std::string("listing_id")), std::string("listing_pub_obs"));
    NT_COMPARE(jStr(r2, std::string("recording_id")), std::string("recording_pub_obs"));
    NT_COMPARE(jStr(r2, std::string("release_id")), std::string("release_pub_obs"));
    NT_VERIFY(!jStr(r2, std::string("artwork_key")).empty());

    // Signed out / disabled provider: private cache entry must not leak, while Core receipt and public row remain.
    NT_VERIFY(jBool(admin.request(std::string("extensions-disable"), {{std::string("id"), extId}}), std::string("ok")));
    const Json readSignedOut = admin.request(std::string("observed-playlists"), {
        {std::string("action"), std::string("read")},
        {std::string("id"), obsId},
    });
    NT_VERIFY(jBool(readSignedOut, std::string("ok")));
    const Json itemsOut = jArr(readSignedOut, std::string("items"));
    NT_COMPARE(itemsOut.size(), 3);

    NT_VERIFY(jStr(asObj(itemsOut.at(0)), std::string("extension_connection_id")).empty());
    NT_COMPARE(jStr(asObj(itemsOut.at(0)), std::string("recording_id")), std::string(recId));
    NT_COMPARE(jStr(asObj(itemsOut.at(0)), std::string("listing_id")), std::string(listingId));

    NT_VERIFY(jStr(asObj(itemsOut.at(1)), std::string("extension_connection_id")).empty());
    NT_VERIFY(jStr(asObj(itemsOut.at(1)), std::string("extension_artwork_ref")).empty());
    NT_VERIFY(jStr(asObj(itemsOut.at(1)), std::string("listing_id")).empty());

    NT_VERIFY(jStr(asObj(itemsOut.at(2)), std::string("extension_connection_id")).empty());
    NT_COMPARE(jStr(asObj(itemsOut.at(2)), std::string("extension_artwork_ref")), std::string("pub-obs-ref"));

    // Stored SQLite archive rows remain unmutated.
    const auto rawRead = obsStore.read(obsId, {}, &obsErr);
    NT_VERIFY(!rawRead.empty());
    for (const auto &obj : jArr(rawRead, "items")) {
        NT_VERIFY(!obj.contains("path"));
        NT_VERIFY(!obj.contains("extension_id"));
        NT_VERIFY(!obj.contains("extension_connection_id"));
        NT_VERIFY(!obj.contains("extension_artwork_ref"));
        NT_VERIFY(!obj.contains("artwork_key"));
    }

    admin.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::playlistTracksHydratesAndUnpinnedMetaCacheAllowsPublicFetch()
{
    using namespace muzaiten::domain;

    const std::string python = findExecStr(std::string("python3"));
    if (python.empty()) NT_SKIP("python3 is not available");

    const auto jpgVec = makeGradientCoverJpegBytes(256, 256, 55);
    NT_VERIFY(!jpgVec.empty());
    const std::string jpgBytes(reinterpret_cast<const char *>(jpgVec.data()), static_cast<std::size_t>(jpgVec.size()));
    const std::string jpgSha = std::string(nt::sha256Hex(jpgBytes));

    const std::string extId = std::string("org.example.plart");
    const std::string pubUri = std::string(MediaRef{extId, "vid-pub-pl"}.toUri());
    const std::string privUri = std::string(MediaRef{extId, "vid-priv-pl"}.toUri());
    const std::string privUriMismatched = std::string(MediaRef{extId, "vid-priv-pl-2"}.toUri());

    // 1. Core playlist + live extension helper: playlist-tracks hydrates public row without leaking private row,
    //    and artwork-sync allows unpinned public mediaItem fetch while keeping mismatched non-empty pin blocked.
    {
        RuntimeFixture fx;
        NT_VERIFY2(fx.seedCore(/*publishSelection=*/true), "Failed to seed Core profile");
        NT_VERIFY(fx.corePath.has_value());
        fx.selectEndpoint();

        const std::string extDir = joinPath(fx.stateRoot, std::string("data/extensions"));
        NT_VERIFY(mkpath(extDir));
        const std::string jpgPath = joinPath(fx.tempDir.path(), std::string("plart-256.jpg"));
        {
            LocalFile f(jpgPath);
            NT_VERIFY(f.open(OpenWriteOnly | OpenTruncate));
            NT_COMPARE(f.write(jpgBytes), jpgBytes.size());
        }
        const std::string logPath = joinPath(fx.tempDir.path(), std::string("plart-fetch.log"));
        const std::string helperPath = joinPath(extDir, std::string("plart-helper.py"));
        const auto pyLit = [](const std::string &s) {
            return jsonStringInner(s);
        };
        {
            LocalFile py(helperPath);
            NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
            std::string script = std::string(R"PY(#!/usr/bin/env python3
import hashlib, json, os, pathlib, sys

LOG_PATH = pathlib.Path(%1)
JPG_PATH = pathlib.Path(%2)
seq = 0
pending = {}
context = {}
staged = {}

def send(kind, **fields):
    print(json.dumps(dict(v=1, type=kind, **fields)), flush=True)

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
             extension={"id": "org.example.plart", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-pl", "name": "Playlist Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "resource.fetch", "media.resolve"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "resource.fetch":
            ticket = params.get("ticket", "")
            ref = params.get("ref", "")
            item = params.get("item", "")
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"fetch:has_ref={'ref' in params}:ref={ref}:item={item}\n")
            cache_dir = pathlib.Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
            rel = f"staged/{ticket}.jpg"
            full = cache_dir / rel
            full.parent.mkdir(parents=True, exist_ok=True)
            data = JPG_PATH.read_bytes()
            full.write_bytes(data)
            staged[ticket] = full
            send("reply", id=msg["id"], result=dict(
                context, ticket=ticket, path=rel, mime="image/jpeg",
                size=len(data), sha256=hashlib.sha256(data).hexdigest(),
                ref=f"art-from-item-{item}", provisional=False))
        elif method == "resource.consumed":
            ticket = params.get("ticket", "")
            p = staged.pop(ticket, None)
            if p is not None:
                p.unlink(missing_ok=True)
            send("reply", id=msg["id"], result=dict(context, ticket=ticket, released=True))
        elif method == "shutdown":
            send("reply", id=msg["id"], result={})
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unknown_method"))
)PY"); script = fmtArg2(script, pyLit(logPath), pyLit(jpgPath));
            NT_COMPARE(py.write(script), script.size());
            py.close();
            NT_VERIFY(chmodFile(helperPath, 0700));
        }
        {
            const Json manifest{
                {std::string("manifest_version"), 1},
                {std::string("id"), extId},
                {std::string("name"), std::string("Fixture Playlist Artwork")},
                {std::string("version"), std::string("1.0.0")},
                {std::string("executable"), helperPath},
                {std::string("protocol_versions"), Json::array({1})},
                {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("resource.fetch"), std::string("media.resolve")})},
                {std::string("services"), Json::array({std::string("plsvc")})},
                {std::string("service_items"), Json::object({
                    {std::string("recording"), Json::object({
                        {std::string("service"), std::string("plsvc")},
                        {std::string("item"), std::string("recording")},
                        {std::string("playable"), true},
                    })},
                })},
                {std::string("destinations"), Json::array({Json::object({
                    {std::string("id"), std::string("home")},
                    {std::string("label"), std::string("Home")},
                })})},
            };
            LocalFile mf(joinPath(extDir, extId + std::string(".extension.json")));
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
        NT_VERIFY(app != nullptr && app->m_catalogueOwner != nullptr);

        JsonIpcClient admin;
        NT_VERIFY(admin.connectTo(fx.socketPath));
        NT_VERIFY(jBool(admin.request(std::string("hello"), {
            {std::string("client_id"), std::string("pl-art-admin")},
            {std::string("access_tier"), std::string("admin")},
        }), std::string("ok")));
        NT_VERIFY(nt::waitFor([&] {
            return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
        }, 10000));
        NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), extId}}), std::string("ok")));
        NT_VERIFY(jBool(admin.request(std::string("extensions-connect"), {{std::string("id"), extId}}), std::string("ok")));
        NT_VERIFY(waitForExtensionCatalogueReady(admin, extId));

        const auto routeEntry = app->serviceRouting()->extension(extId);
        NT_VERIFY(routeEntry.has_value());
        const std::string connId = std::string(routeEntry->activeConnectionId);
        NT_VERIFY(!connId.empty());

        AppCore::CachedExtensionTrackMeta pubMeta;
        pubMeta.artworkRef = "pub-pl-ref";
        pubMeta.artworkSha256 = jpgSha;
        pubMeta.listingId = "listing_pub_pl";
        app->m_extensionTrackMetaCache.insert_or_assign(
            "ext-owner|0|" + extId + "||" + pubUri, pubMeta);

        AppCore::CachedExtensionTrackMeta privMeta;
        privMeta.artworkRef = "priv-pl-ref";
        privMeta.artworkSha256 = jpgSha;
        privMeta.listingId = "listing_priv_pl";
        app->m_extensionTrackMetaCache.insert_or_assign(
            "ext-owner|1|" + extId + "|" + connId + "|" + privUri, privMeta);
        app->m_extensionTrackMetaCache.insert_or_assign(
            "ext-owner|1|" + extId + "|other-stale-pin|" + privUriMismatched, privMeta);

        // Seed public Core recording + listing records so LibraryReader::corePlaylists routes both rows.
        using namespace muzaiten::musicdata;
        const std::string pubRecId = TypeId::mint("recording").format();
        const std::string pubListId = TypeId::mint("listing").format();
        const std::string pubLinkId = TypeId::mint("link").format();
        const std::string privRecId = TypeId::mint("recording").format();
        const std::string privListId = TypeId::mint("listing").format();
        const std::string privLinkId = TypeId::mint("link").format();
        std::string origin;
        {
            auto core = CoreStore::open(*fx.corePath);
            NT_VERIFY(core.has_value());
            auto install = core->installation();
            NT_VERIFY(install.has_value());
            origin = install->writerOrigin;
        }
        {
            const auto mkListing = [](const std::string &id, const std::string &key) {
                auto obj = object();
                setMember(obj, "id", stringValue(id));
                setMember(obj, "scope", stringValue("public"));
                setMember(obj, "service", stringValue("plsvc"));
                setMember(obj, "key", stringValue(key));
                return obj;
            };
            const auto mkRec = [](const std::string &id) {
                auto obj = object();
                setMember(obj, "id", stringValue(id));
                return obj;
            };
            const auto mkLink = [&](const std::string &id, const std::string &from, const std::string &to) {
                auto obj = object();
                setMember(obj, "id", stringValue(id));
                setMember(obj, "origin", stringValue(origin));
                setMember(obj, "relation", stringValue("listing-of"));
                setMember(obj, "from", stringValue(from));
                setMember(obj, "to", stringValue(to));
                setMember(obj, "state", stringValue("accepted"));
                setMember(obj, "at", Value{std::uint64_t{1}});
                setMember(obj, "supersedes", Value{Value::Array{}});
                return obj;
            };
            AdmitCatalogue batch;
            batch.carrier = Carrier::Mhm;
            batch.records = {
                {RecordKind::Recording, encodeRecord(mkRec(pubRecId))},
                {RecordKind::Listing, encodeRecord(mkListing(pubListId, "vid-pub-pl"))},
                {RecordKind::Link, encodeRecord(mkLink(pubLinkId, pubListId, pubRecId))},
                {RecordKind::Recording, encodeRecord(mkRec(privRecId))},
                {RecordKind::Listing, encodeRecord(mkListing(privListId, "vid-priv-pl"))},
                {RecordKind::Link, encodeRecord(mkLink(privLinkId, privListId, privRecId))},
            };
            std::optional<CoreResult<CoreCommandOutcome>> admitted;
            const auto admitReq = app->m_catalogueOwner->submit(
                app->aliveToken(), muzaiten::domain::CoreCommand{"pl-art-seed", std::move(batch), {}},
                [&](CoreResult<CoreCommandOutcome> res) { admitted.emplace(std::move(res)); });
            NT_VERIFY2(admitReq.has_value(), admitReq.error().detail.c_str());
            NT_VERIFY(nt::waitFor([&] { return admitted.has_value(); }, 5000));
            NT_VERIFY2(admitted->has_value(), admitted->error().detail.c_str());
        }

        CreatePlaylist cmd;
        cmd.name = "Extension Art Playlist";
        PlaylistItem pubItem;
        pubItem.trackPath = pubUri;
        pubItem.titleSnapshot = "Pub Track";
        pubItem.recordingId = pubRecId;
        pubItem.boundSourceId = pubListId;
        pubItem.extensionListing = TrackListingIdentity{"plsvc", "vid-pub-pl", {}, {}, {}, false};
        pubItem.status = PlaylistItemStatus::Matched;
        cmd.occurrences.push_back(LocalCatalogue::playlistInput(pubItem));
        PlaylistItem privItem;
        privItem.trackPath = privUri;
        privItem.titleSnapshot = "Priv Track";
        privItem.recordingId = privRecId;
        privItem.boundSourceId = privListId;
        privItem.extensionListing = TrackListingIdentity{"plsvc", "vid-priv-pl", {}, {}, {}, false};
        privItem.status = PlaylistItemStatus::Matched;
        cmd.occurrences.push_back(LocalCatalogue::playlistInput(privItem));

        std::optional<CoreResult<CoreCommandOutcome>> created;
        const auto createReq = app->m_catalogueOwner->submit(
            app->aliveToken(), muzaiten::domain::CoreCommand{"pl-art-create", PlaylistCommand{std::move(cmd)}, {}},
            [&](CoreResult<CoreCommandOutcome> res) { created.emplace(std::move(res)); });
        NT_VERIFY2(createReq.has_value(), createReq.error().detail.c_str());
        NT_VERIFY(nt::waitFor([&] { return created.has_value(); }, 5000));
        NT_VERIFY2(created->has_value(), created->error().detail.c_str());
        const std::string corePlId = std::string(created->value().playlistId.value_or(""));
        NT_VERIFY(!corePlId.empty());

        const Json plRep = admin.request(std::string("playlist-tracks"), {
            {std::string("core_id"), corePlId},
        });
        NT_VERIFY(jBool(plRep, std::string("ok")));
        const Json plItems = jArr(plRep, std::string("items"));
        NT_COMPARE(plItems.size(), 2);
        const Json tPub = jObj(asObj(plItems.at(0)), std::string("track"));
        const Json tPriv = jObj(asObj(plItems.at(1)), std::string("track"));
        NT_VERIFY2(jStr(tPub, std::string("extension_artwork_ref")) == std::string("pub-pl-ref"),
                 std::string(jDump(plRep)).c_str());
        NT_COMPARE(jStr(tPub, std::string("listing_id")), std::string(pubListId));
        NT_VERIFY(!jStr(tPub, std::string("artwork_key")).empty());
        NT_VERIFY(jStr(tPriv, std::string("extension_artwork_ref")).empty());

        const Json syncRep = admin.request(std::string("artwork-sync"), {
            {std::string("idle_ms"), 0},
            {std::string("items"), Json::array({
                Json::object({
                    {std::string("key"), std::string("unpinned-priv-cached")},
                    {std::string("source"), std::string("extension")},
                    {std::string("media_uri"), privUri},
                    {std::string("extension_id"), extId},
                    {std::string("connection_id"), std::string{}},
                    {std::string("artwork_ref"), std::string{}},
                    {std::string("priority"), std::string("viewport")},
                    {std::string("tier"), 256},
                }),
                Json::object({
                    {std::string("key"), std::string("mismatched-pin")},
                    {std::string("source"), std::string("extension")},
                    {std::string("media_uri"), privUriMismatched},
                    {std::string("extension_id"), extId},
                    {std::string("connection_id"), connId},
                    {std::string("artwork_ref"), std::string{}},
                    {std::string("priority"), std::string("viewport")},
                    {std::string("tier"), 256},
                }),
            })},
        });
        NT_VERIFY(jBool(syncRep, std::string("ok")));
        NT_COMPARE(jStr(findSyncResultByKey(syncRep, std::string("mismatched-pin")), std::string("status")),
                 std::string("transient_missing"));

        NT_VERIFY(admin.waitForEvent([&](const Json &ev) {
            if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
            for (const auto &v : jArr(ev, std::string("items"))) {
                const auto row = asObj(v);
                if (jStr(row, std::string("key")) == std::string("unpinned-priv-cached")
                    && jStr(row, std::string("status")) == std::string("ready")
                    && jStr(row, std::string("content_id")) == jpgSha) {
                    return true;
                }
            }
            return false;
        }, 10000));

        LocalFile logFile(logPath);
        NT_VERIFY(logFile.open(OpenReadOnly));
        const std::string logText = std::string(logFile.readAll());
        NT_VERIFY2(logText.contains(std::string("fetch:has_ref=False:ref=:item=vid-priv-pl")), std::string(logText).c_str());
        NT_VERIFY2(!logText.contains(std::string("priv-pl-ref")), std::string(logText).c_str());
        NT_VERIFY2(!logText.contains(std::string("vid-priv-pl-2")), std::string(logText).c_str());

        admin.close();
        runtime.shutdown();
        NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
    }

    // 2. Legacy SQLite playlist: playlist-tracks hydrates public row and never leaks private row.
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        fx.selectEndpoint();
        const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
        const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
        const auto restoreEnv = nt::makeScopeGuard([&] {
            if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
            else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
            if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
            else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
        });
        setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
        ::unsetenv("MUZAITEN_STORE_GENERATION");
        RuntimeHost runtime(RuntimeHost::Mode::Inline);
        runtime.start(StoreGeneration::select());
        NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
        auto *app = runtime.inlineRuntime();
        NT_VERIFY(app != nullptr && app->m_playlistDb != nullptr);

        JsonIpcClient admin;
        NT_VERIFY(admin.connectTo(fx.socketPath));
        NT_VERIFY(jBool(admin.request(std::string("hello"), {
            {std::string("client_id"), std::string("pl-legacy-art")},
            {std::string("access_tier"), std::string("admin")},
        }), std::string("ok")));

        AppCore::CachedExtensionTrackMeta pubMeta;
        pubMeta.artworkRef = "pub-pl-ref";
        pubMeta.artworkSha256 = jpgSha;
        pubMeta.listingId = "listing_pub_pl";
        app->m_extensionTrackMetaCache.insert_or_assign(
            "ext-owner|0|" + extId + "||" + pubUri, pubMeta);

        AppCore::CachedExtensionTrackMeta privMeta;
        privMeta.artworkRef = "priv-pl-ref";
        privMeta.artworkSha256 = jpgSha;
        privMeta.listingId = "listing_priv_pl";
        app->m_extensionTrackMetaCache.insert_or_assign(
            "ext-owner|1|" + extId + "|acct-other|" + privUri, privMeta);

        const std::int64_t plId = app->m_playlistDb->createPlaylist("Legacy Ext Art");
        NT_VERIFY(plId > 0);
        PlaylistItem pubItem;
        pubItem.trackPath = pubUri;
        pubItem.titleSnapshot = "Pub Track";
        pubItem.status = PlaylistItemStatus::Matched;
        PlaylistItem privItem;
        privItem.trackPath = privUri;
        privItem.titleSnapshot = "Priv Track";
        privItem.status = PlaylistItemStatus::Matched;
        NT_COMPARE(app->m_playlistDb->appendItems(plId, {pubItem, privItem}).size(), std::size_t(2));

        const Json plRep = admin.request(std::string("playlist-tracks"), {{std::string("id"), plId}});
        NT_VERIFY(jBool(plRep, std::string("ok")));
        const Json plItems = jArr(plRep, std::string("items"));
        NT_COMPARE(plItems.size(), 2);
        NT_COMPARE(jStr(jObj(asObj(plItems.at(0)), std::string("track")), std::string("extension_artwork_ref")),
                 std::string("pub-pl-ref"));
        NT_COMPARE(jStr(jObj(asObj(plItems.at(0)), std::string("track")), std::string("listing_id")),
                 std::string("listing_pub_pl"));
        NT_VERIFY(!jStr(jObj(asObj(plItems.at(0)), std::string("track")), std::string("artwork_key")).empty());
        NT_VERIFY(jStr(jObj(asObj(plItems.at(1)), std::string("track")), std::string("extension_artwork_ref")).empty());

        admin.close();
        runtime.shutdown();
        NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
    }
}

void RuntimeIpcV2Test::playlistExtensionTracksCoreAndLegacy()
{
    const auto ok = [](const Json &r) { return jBool(r, std::string("ok")); };

    // Part 1: Core mode with already-admitted, freshly browsed (catalogue coords), and unmaterialized extension tracks,
    // plus mixed local + extension order preservation and observed-diff direct add.
    {
        RuntimeFixture fx;
        NT_VERIFY2(fx.seedCore(), "Failed to seed Core profile");

        const std::string extId = std::string("fixture.ipc.plext");
        const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
        NT_VERIFY(mkpath(manifestDir.path()));
        const std::string helperPath = joinPath(fx.tempDir.path(), std::string("ipc_plext_helper.py"));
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

def make_track(key, title, artist, album, dur_ms):
    return {
        "ref": {"service": "psvc", "item": "recording", "key": key},
        "subject_kind": "recording",
        "scope": "account",
        "fields": {
            "title": title,
            "credits": [{"name": artist}],
            "release": {"title": album},
            "duration_ms": dur_ms,
        },
        "listing": {"service": "psvc", "item": "recording", "key": key, "scope": "account", "playable": True},
    }

PL_ITEM = {
    "ref": {"service": "psvc", "item": "playlist", "key": "obs-pl-1"},
    "subject_kind": "playlist",
    "scope": "account",
    "editable": True,
    "fields": {"title": "Saved Service Mix"},
}

HOME_ITEMS = [
    make_track("ext-admitted", "Already Admitted Song", "Ext Artist A", "Ext Album A", 191000),
    make_track("ext-fresh", "Fresh Browsed Song", "Ext Artist B", "Ext Album B", 205000),
    PL_ITEM,
]

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.plext", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-plext", "name": "Playlist Ext Fixture"})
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
            if ref.get("key") == "obs-pl-1":
                reply(msg["id"], **context, item=PL_ITEM,
                      items=[make_track("obs-t1", "Observed Song 1", "Obs Artist", "Obs Album", 180000)],
                      next=None, collection_kind="finite", ordering="manual", total_count=1)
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
                {std::string("name"), std::string("Fixture Playlist Ext")},
                {std::string("version"), std::string("1.0.0")},
                {std::string("executable"), helperPath},
                {std::string("protocol_versions"), Json::array({1})},
                {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("media.resolve"), std::string("actions")})},
                {std::string("services"), Json::array({std::string("psvc")})},
                {std::string("service_items"), Json::object({
                    {std::string("recording"), Json::object({{std::string("service"), std::string("psvc")}, {std::string("item"), std::string("recording")}, {std::string("playable"), true}})},
                    {std::string("playlist"), Json::object({{std::string("service"), std::string("psvc")}, {std::string("item"), std::string("playlist")}})},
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

        NT_VERIFY2(fx.start(), "Failed to start Core runtime");
        JsonIpcClient admin;
        NT_VERIFY(admin.connectTo(fx.socketPath));
        const Json hello = admin.request(std::string("hello"), {
            {std::string("client_id"), std::string("plext-core")},
            {std::string("access_tier"), std::string("admin")},
        });
        NT_VERIFY(ok(hello));

        NT_VERIFY(ok(admin.request(std::string("library-scan-start"))));
        NT_VERIFY(nt::waitFor([&] {
            const auto st = admin.request(std::string("library-scan-status"));
            return ok(st) && !jBool(st, std::string("running")) && jVal(st, std::string("last_outcome")).is_object();
        }, 15000));

        NT_VERIFY(nt::waitFor([&] {
            return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
        }, 10000));
        NT_VERIFY(ok(admin.request(std::string("extensions-enable"), {{std::string("id"), extId}})));
        NT_VERIFY(ok(admin.request(std::string("extensions-connect"), {{std::string("id"), extId}})));
        NT_VERIFY2(waitForExtensionCatalogueReady(admin, extId), "Fixture plext catalogue not ready");

        // Open catalogue and browse home page so ext-admitted & ext-fresh are visible on route.
        const Json openRep = admin.request(std::string("extension-catalogue-open"), {
            {std::string("extension_id"), extId},
            {std::string("destination"), std::string("home")},
        });
        NT_VERIFY(ok(openRep));
        const std::string routeId = jStr(openRep, std::string("route_id"));
        const Json pageRep = admin.request(std::string("extension-catalogue-browse"), {
            {std::string("route_id"), routeId},
            {std::string("destination"), std::string("home")},
        });
        NT_VERIFY(ok(pageRep));
        const std::int64_t pageSerial = jInt64(pageRep, std::string("serial"), 0);
        const std::string connId = jStr(jObj(pageRep, std::string("session")), std::string("connection_id"));
        NT_VERIFY(pageSerial > 0 && !connId.empty());

        const std::string uriAdmitted = ("muzaiten-ext:" + extId + "/ext-admitted");
        const std::string uriFresh = ("muzaiten-ext:" + extId + "/ext-fresh");
        const std::string uriUnseen = ("muzaiten-ext:" + extId + "/ext-unseen");

        // Pre-admit ext-admitted by rating it first so case (a) is already materialized in Core.
        const Json rateRep = admin.request(std::string("rate"), {
            {std::string("path"), uriAdmitted},
            {std::string("extension_connection_id"), connId},
            {std::string("rating"), 80},
        });
        NT_VERIFY2(ok(rateRep), std::string(jDump(rateRep)).c_str());

        // (b) + (c): playlist-create with mixed local + freshly browsed extension track (via catalogue coords) + local.
        const Json created = admin.request(std::string("playlist-create"), {
            {std::string("name"), std::string("Mixed Core Playlist")},
            {std::string("paths"), Json::array({fx.track1Path, uriFresh, fx.track2Path})},
            {std::string("items"), Json::array({
                Json::object({{std::string("path"), fx.track1Path}}),
                Json::object({
                    {std::string("path"), uriFresh},
                    {std::string("extension_connection_id"), connId},
                    {std::string("title"), std::string("Fresh Browsed Song")},
                    {std::string("artist"), std::string("Ext Artist B")},
                    {std::string("album"), std::string("Ext Album B")},
                    {std::string("duration_ms"), 205000},
                    {std::string("route_id"), routeId},
                    {std::string("serial"), pageSerial},
                    {std::string("detail"), false},
                    {std::string("row"), 1},
                }),
                Json::object({{std::string("path"), fx.track2Path}}),
            })},
        });
        NT_VERIFY2(ok(created), std::string(jDump(created)).c_str());
        NT_COMPARE(jInt(created, std::string("added")), 3);
        const std::string corePlId = jStr(created, std::string("core_id"));
        NT_VERIFY(!corePlId.empty());

        auto readPl = [&] {
            return admin.request(std::string("playlist-tracks"), {{std::string("core_id"), corePlId}});
        };
        const Json afterCreate = readPl();
        NT_VERIFY(ok(afterCreate));
        const Json createdItems = jArr(afterCreate, std::string("items"));
        NT_COMPARE(createdItems.size(), 3);
        NT_COMPARE(jStr(jObj(asObj(createdItems.at(0)), std::string("track")), std::string("path")), fx.track1Path);
        const Json freshRow = asObj(createdItems.at(1));
        const Json freshTrack = jObj(freshRow, std::string("track"));
        NT_COMPARE(jStr(freshRow, std::string("status")), std::string("matched"));
        NT_COMPARE(jStr(freshTrack, std::string("path")), uriFresh);
        NT_VERIFY(jStr(freshRow, std::string("recording_id")).starts_with(std::string("recording_")));
        NT_VERIFY(jStr(freshTrack, std::string("recording_id")).starts_with(std::string("recording_")));
        NT_VERIFY(jStr(freshTrack, std::string("listing_id")).starts_with(std::string("listing_")));
        NT_COMPARE(jStr(freshTrack, std::string("extension_connection_id")), connId);
        NT_COMPARE(jStr(jObj(asObj(createdItems.at(2)), std::string("track")), std::string("path")), fx.track2Path);

        // (a) + unmaterialized bare extension item + local via playlist-add-items preserving exact order.
        const Json addedRep = admin.request(std::string("playlist-add-items"), {
            {std::string("core_id"), corePlId},
            {std::string("items"), Json::array({
                Json::object({{std::string("path"), uriAdmitted}, {std::string("extension_connection_id"), connId}}),
                Json::object({{std::string("path"), fx.track1Path}}),
                Json::object({
                    {std::string("path"), uriUnseen},
                    {std::string("extension_connection_id"), connId},
                    {std::string("title"), std::string("Unseen Extension Track")},
                    {std::string("artist"), std::string("Unseen Artist")},
                    {std::string("album"), std::string("Unseen Album")},
                    {std::string("duration_ms"), 144000},
                }),
            })},
        });
        NT_VERIFY2(ok(addedRep), std::string(jDump(addedRep)).c_str());
        NT_COMPARE(jInt(addedRep, std::string("added")), 3);

        const Json afterAdd = readPl();
        NT_VERIFY(ok(afterAdd));
        const Json addedItems = jArr(afterAdd, std::string("items"));
        NT_COMPARE(addedItems.size(), 6);
        NT_COMPARE(jStr(jObj(asObj(addedItems.at(3)), std::string("track")), std::string("path")), uriAdmitted);
        NT_VERIFY(jStr(jObj(asObj(addedItems.at(3)), std::string("track")), std::string("listing_id")).starts_with(std::string("listing_")));
        NT_COMPARE(jStr(jObj(asObj(addedItems.at(3)), std::string("track")), std::string("extension_connection_id")), connId);
        NT_COMPARE(jStr(jObj(asObj(addedItems.at(4)), std::string("track")), std::string("path")), fx.track1Path);
        const Json unseenTrack = jObj(asObj(addedItems.at(5)), std::string("track"));
        NT_COMPARE(jStr(unseenTrack, std::string("path")), uriUnseen);
        NT_VERIFY(jStr(unseenTrack, std::string("recording_id")).starts_with(std::string("recording_")));
        NT_VERIFY(jStr(unseenTrack, std::string("listing_id")).starts_with(std::string("listing_")));
        NT_COMPARE(jStr(unseenTrack, std::string("extension_connection_id")), connId);

        // playlist-insert-items with mixed extension + local after occurrence 0.
        const std::string firstOcc = jStr(asObj(addedItems.at(0)), std::string("occurrence_id"));
        const Json insertedRep = admin.request(std::string("playlist-insert-items"), {
            {std::string("core_id"), corePlId},
            {std::string("expected_playlist_revision"), jVal(afterAdd, std::string("revision"))},
            {std::string("playlist_basis"), jVal(afterAdd, std::string("playlist_basis"))},
            {std::string("store_generation"), jStr(hello, std::string("generation"))},
            {std::string("after_occurrence_id"), firstOcc},
            {std::string("paths"), Json::array({uriFresh, fx.track2Path})},
            {std::string("items"), Json::array({
                Json::object({{std::string("path"), uriFresh}, {std::string("extension_connection_id"), connId}}),
                Json::object({{std::string("path"), fx.track2Path}}),
            })},
        });
        NT_VERIFY2(ok(insertedRep), std::string(jDump(insertedRep)).c_str());
        const Json afterInsert = jArr(readPl(), std::string("items"));
        NT_COMPARE(afterInsert.size(), 8);
        NT_COMPARE(jStr(jObj(asObj(afterInsert.at(0)), std::string("track")), std::string("path")), fx.track1Path);
        NT_COMPARE(jStr(jObj(asObj(afterInsert.at(1)), std::string("track")), std::string("path")), uriFresh);
        NT_COMPARE(jStr(jObj(asObj(afterInsert.at(2)), std::string("track")), std::string("path")), fx.track2Path);
        NT_COMPARE(jStr(jObj(asObj(afterInsert.at(3)), std::string("track")), std::string("path")), uriFresh);

        // Observe the remote playlist via catalogue detail, then add an extension track to its draft via observed-diff
        // without the track ever being in the Queue.
        const Json detailRep = admin.request(std::string("extension-catalogue-detail"), {
            {std::string("route_id"), routeId},
            {std::string("kind"), std::string("playlist")},
            {std::string("service"), std::string("psvc")},
            {std::string("item"), std::string("playlist")},
            {std::string("key"), std::string("obs-pl-1")},
        });
        NT_VERIFY2(ok(detailRep), std::string(jDump(detailRep)).c_str());
        const Json obsList = admin.request(std::string("observed-playlists"), {{std::string("action"), std::string("list")}});
        NT_VERIFY(ok(obsList));
        NT_COMPARE(jArr(obsList, std::string("playlists")).size(), 1);
        const std::string obsId = jStr(asObj(jArr(obsList, std::string("playlists")).at(0)), std::string("id"));
        NT_VERIFY(!obsId.empty());
        NT_VERIFY(jArr(admin.request(std::string("queue")), std::string("tracks")).empty());

        const Json obsAdded = admin.request(std::string("observed-diff"), {
            {std::string("action"), std::string("add")},
            {std::string("id"), obsId},
            {std::string("items"), Json::array({
                Json::object({
                    {std::string("path"), uriUnseen},
                    {std::string("extension_connection_id"), connId},
                    {std::string("title"), std::string("Unseen Extension Track")},
                    {std::string("artist"), std::string("Unseen Artist")},
                }),
            })},
        });
        NT_VERIFY2(ok(obsAdded), std::string(jDump(obsAdded)).c_str());
        NT_COMPARE(jArr(obsAdded, std::string("items")).size(), 2);
        NT_COMPARE(jArr(obsAdded, std::string("hunks")).size(), 1);
        NT_COMPARE(jStr(asObj(jArr(obsAdded, std::string("hunks")).at(0)), std::string("kind")), std::string("add"));
        // Upstream observed archive remains untouched (local draft only).
        const Json obsSaved = admin.request(std::string("observed-playlists"), {
            {std::string("action"), std::string("read")},
            {std::string("id"), obsId},
        });
        NT_VERIFY(ok(obsSaved));
        NT_COMPARE(jArr(obsSaved, std::string("items")).size(), 1);

        admin.close();
        fx.stop();
    }

    // Part 2: Legacy mode playlist-create, playlist-add-items, and playlist-insert-items with extension tracks.
    {
        RuntimeFixture fx;
        NT_VERIFY2(fx.seed(), "Failed to seed legacy profile");
        NT_VERIFY2(fx.start(), "Failed to start legacy runtime");
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        const Json hello = client.request(std::string("hello"), {
            {std::string("client_id"), std::string("plext-legacy")},
            {std::string("access_tier"), std::string("admin")},
        });
        NT_VERIFY(ok(hello));

        const std::string extUri1 = std::string("muzaiten-ext:ytm/vid-legacy-1");
        const std::string extUri2 = std::string("muzaiten-ext:ytm/vid-legacy-2");

        const Json created = client.request(std::string("playlist-create"), {
            {std::string("name"), std::string("Legacy Mixed")},
            {std::string("paths"), Json::array({fx.track1Path, extUri1})},
            {std::string("items"), Json::array({
                Json::object({{std::string("path"), fx.track1Path}}),
                Json::object({
                    {std::string("path"), extUri1},
                    {std::string("title"), std::string("Legacy Ext Song 1")},
                    {std::string("artist"), std::string("Legacy Ext Artist")},
                    {std::string("album"), std::string("Legacy Ext Album")},
                    {std::string("duration_ms"), 210000},
                }),
            })},
        });
        NT_VERIFY2(ok(created), std::string(jDump(created)).c_str());
        const std::int64_t plId = jInt64(created, std::string("id"), 0);
        NT_VERIFY(plId > 0);
        NT_COMPARE(jInt(created, std::string("added")), 2);

        const Json added = client.request(std::string("playlist-add-items"), {
            {std::string("id"), plId},
            {std::string("paths"), Json::array({extUri2})},
            {std::string("items"), Json::array({
                Json::object({
                    {std::string("path"), extUri2},
                    {std::string("title"), std::string("Legacy Ext Song 2")},
                    {std::string("artist"), std::string("Legacy Ext Artist 2")},
                    {std::string("duration_ms"), 185000},
                }),
            })},
        });
        NT_VERIFY2(ok(added), std::string(jDump(added)).c_str());
        NT_COMPARE(jInt(added, std::string("added")), 1);

        const Json page = client.request(std::string("playlist-tracks"), {{std::string("id"), plId}});
        NT_VERIFY(ok(page));
        const Json items = jArr(page, std::string("items"));
        NT_COMPARE(items.size(), 3);
        NT_COMPARE(jStr(jObj(asObj(items.at(0)), std::string("track")), std::string("path")), fx.track1Path);
        const Json extRow1 = jObj(asObj(items.at(1)), std::string("track"));
        NT_COMPARE(jStr(extRow1, std::string("path")), extUri1);
        NT_COMPARE(jStr(extRow1, std::string("title")), std::string("Legacy Ext Song 1"));
        NT_COMPARE(jStr(extRow1, std::string("artist")), std::string("Legacy Ext Artist"));
        const Json extRow2 = jObj(asObj(items.at(2)), std::string("track"));
        NT_COMPARE(jStr(extRow2, std::string("path")), extUri2);
        NT_COMPARE(jStr(extRow2, std::string("title")), std::string("Legacy Ext Song 2"));

        // Guarded playlist-insert-items with extension track in legacy mode.
        const std::int64_t firstItemId = jInt64(asObj(items.at(0)), std::string("item_id"), 0);
        const Json ins = client.request(std::string("playlist-insert-items"), {
            {std::string("id"), plId},
            {std::string("expected_playlist_revision"), jVal(page, std::string("revision"))},
            {std::string("playlist_basis"), jVal(page, std::string("playlist_basis"))},
            {std::string("store_generation"), jStr(hello, std::string("generation"))},
            {std::string("after_item_id"), firstItemId},
            {std::string("paths"), Json::array({extUri2})},
            {std::string("items"), Json::array({Json::object({{std::string("path"), extUri2}, {std::string("title"), std::string("Inserted Ext")}})})},
        });
        NT_VERIFY2(ok(ins), std::string(jDump(ins)).c_str());
        const Json afterIns = jArr(client.request(std::string("playlist-tracks"), {{std::string("id"), plId}}), std::string("items"));
        NT_COMPARE(afterIns.size(), 4);
        NT_COMPARE(jStr(jObj(asObj(afterIns.at(1)), std::string("track")), std::string("path")), extUri2);

        client.close();
        fx.stop();
    }
}

void RuntimeIpcV2Test::transientCommunityPlaylistsStayTransientAndSaveCopy()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreEnv = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    ::unsetenv("MUZAITEN_STORE_GENERATION");

    const std::string extId = std::string("example.transient.playlists");
    LocalDir manifestDir(fx.stateRoot + std::string("/data/extensions"));
    NT_VERIFY(manifestDir.mkpath(std::string(".")));
    const std::string helperPath = fx.stateRoot + std::string("/transient_pl_helper.py");
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/env python3
import json, sys

context = {}
next_id = 1
pending = {}

def send(kind, **fields):
    msg = {"v": 1, "type": kind, **fields}
    sys.stdout.write(json.dumps(msg) + "\n")
    sys.stdout.flush()

def req(tag, method, params):
    global next_id
    rid = next_id
    next_id += 1
    pending[rid] = tag
    send("request", id=rid, method=method, params=params, deadline_ms=5000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

def make_track(key, title):
    return {
        "ref": {"service": "tsvc", "item": "recording", "key": key},
        "subject_kind": "recording",
        "scope": "public",
        "fields": {"title": title, "duration_ms": 180000},
        "credits": [{"name": "Artist"}],
        "listing": {"service": "tsvc", "item": "recording", "key": key, "scope": "public", "playable": True},
    }

ITEMS = {
    "pl-community": ({"ref": {"service": "tsvc", "item": "playlist", "key": "pl-community"},
                      "subject_kind": "playlist", "scope": "public", "editable": False,
                      "fields": {"title": "Community List"}},
                     [make_track("c-1", "Community Track 1")], "finite"),
    "pl-editorial": ({"ref": {"service": "tsvc", "item": "playlist", "key": "pl-editorial"},
                      "subject_kind": "playlist", "scope": "public",
                      "fields": {"title": "Editorial List"}},
                     [make_track("e-1", "Editorial Track 1")], "finite"),
    "pl-mix": ({"ref": {"service": "tsvc", "item": "playlist", "key": "pl-mix"},
                "subject_kind": "playlist", "scope": "public",
                "fields": {"title": "Generated Mix"}},
               [make_track("m-1", "Mix Track 1")], "generated"),
    "pl-mix-editable": ({"ref": {"service": "tsvc", "item": "playlist", "key": "pl-mix-editable"},
                         "subject_kind": "playlist", "scope": "account", "editable": True,
                         "fields": {"title": "Generated Editable Mix"}},
                        [make_track("me-1", "Mix Editable Track 1")], "generated"),
    "pl-owned": ({"ref": {"service": "tsvc", "item": "playlist", "key": "pl-owned"},
                  "subject_kind": "playlist", "scope": "account", "editable": True,
                  "fields": {"title": "Owned List"}},
                 [make_track("o-1", "Owned Track 1")], "finite"),
    "pl-existing": ({"ref": {"service": "tsvc", "item": "playlist", "key": "pl-existing"},
                     "subject_kind": "playlist", "scope": "account", "editable": False,
                     "fields": {"title": "Previously Saved"}},
                    [make_track("x-1", "Refreshed Track 1"), make_track("x-2", "Refreshed Track 2")], "finite"),
    "alb-1": ({"ref": {"service": "tsvc", "item": "release", "key": "alb-1"},
               "subject_kind": "release", "scope": "public",
               "fields": {"title": "Album One"}},
              [make_track("a-1", "Album Track 1")], "finite"),
}

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "example.transient.playlists", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-tp", "name": "TP"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "media.resolve"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            reply(msg["id"], **context, items=[], next=None, total_count=0)
        elif method == "catalogue.detail":
            key = (params.get("ref") or {}).get("key", "")
            if key in ITEMS:
                item, rows, ckind = ITEMS[key]
                reply(msg["id"], **context, item=item, items=rows, next=None,
                      collection_kind=ckind, total_count=len(rows))
            else:
                send("reply", id=msg["id"], error=dict(context, code="unknown_item"))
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
            {std::string("name"), std::string("Transient Playlists Fixture")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("media.resolve")})},
            {std::string("services"), Json::array({std::string("tsvc")})},
            {std::string("service_items"), Json::object({
                {std::string("recording"), Json::object({{std::string("service"), std::string("tsvc")}, {std::string("item"), std::string("recording")}, {std::string("playable"), true}})},
                {std::string("release"), Json::object({{std::string("service"), std::string("tsvc")}, {std::string("item"), std::string("release")}})},
                {std::string("playlist"), Json::object({{std::string("service"), std::string("tsvc")}, {std::string("item"), std::string("playlist")}})},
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

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    auto *app = runtime.inlineRuntime();
    NT_VERIFY(app != nullptr);

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("transient-pl-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), extId}}), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("extensions-connect"), {{std::string("id"), extId}}), std::string("ok")));
    NT_VERIFY(waitForExtensionCatalogueReady(admin, extId));

    const auto openRep = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), extId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(jBool(openRep, std::string("ok")));
    const std::string routeId = jStr(openRep, std::string("route_id"));
    const auto openDetail = [&](const std::string &itemType, const std::string &key, const std::string &kind) {
        return admin.request(std::string("extension-catalogue-detail"), {
            {std::string("route_id"), routeId},
            {std::string("service"), std::string("tsvc")},
            {std::string("item"), itemType},
            {std::string("key"), key},
            {std::string("kind"), kind},
        });
    };
    const auto listObserved = [&] {
        const auto rep = admin.request(std::string("observed-playlists"), {{std::string("action"), std::string("list")}});
        if (!jBool(rep, std::string("ok"))) return Json::array({rep});
        return jArr(rep, std::string("playlists"));
    };

    // Seed a previously saved playlist under the bound account pin to test reopen refresh.
    const auto routing = app->serviceRouting();
    const auto provider = ObservedPlayback::activeProvider(*routing, extId);
    NT_VERIFY(provider.has_value());
    const ObservedPlaylists obsStore(app->m_stores.profile());
    std::string seedErr;
    const Json seedPayload{
        {std::string("kind"), std::string("item")},
        {std::string("collection_kind"), std::string("finite")},
        {std::string("account_pin"), std::string(provider->activeAccountId)},
        {std::string("session"), Json::object({
            {std::string("extension_id"), extId},
            {std::string("connection_id"), std::string(provider->activeConnectionId)},
            {std::string("connection_generation"), 1},
            {std::string("process_generation"), 1},
        })},
        {std::string("item"), Json::object({
            {std::string("kind"), std::string("playlist")},
            {std::string("title"), std::string("Previously Saved")},
            {std::string("source"), Json::object({{std::string("service"), std::string("tsvc")}, {std::string("item"), std::string("playlist")}, {std::string("key"), std::string("pl-existing")}})},
        })},
        {std::string("total_count"), 1},
        {std::string("has_more"), false},
        {std::string("items"), Json::array({Json::object({
            {std::string("kind"), std::string("recording")},
            {std::string("title"), std::string("Old Track")},
            {std::string("source"), Json::object({{std::string("service"), std::string("tsvc")}, {std::string("item"), std::string("recording")}, {std::string("key"), std::string("x-0")}})},
            {std::string("listing"), Json::object({{std::string("service"), std::string("tsvc")}, {std::string("item"), std::string("recording")}, {std::string("key"), std::string("x-0")}, {std::string("playable"), std::string("playable")}})},
        })})},
    };
    const auto seeded = obsStore.observe(
        seedPayload, &seedErr);
    NT_VERIFY2(!seeded.empty(), seedErr.c_str());
    const std::string existingId = jStr(seeded, "id");
    const std::string existingRev = jStr(seeded, "revision");
    NT_COMPARE(listObserved().size(), 1);

    // 1. Non-editable, omitted-editable, and generated playlists remain transient.
    for (const std::string &key : {std::string("pl-community"), std::string("pl-editorial"), std::string("pl-mix"), std::string("pl-mix-editable")}) {
        const auto det = openDetail(std::string("playlist"), key, std::string("playlist"));
        NT_VERIFY2(jBool(det, std::string("ok")), std::string(jDump(det)).c_str());
        NT_VERIFY2(jStr(det, std::string("observed_revision")).empty(), std::string(key).c_str());
        if (key == std::string("pl-community")) {
            NT_VERIFY(jObj(det, std::string("item")).contains(std::string("editable")));
            NT_COMPARE(jBool(jObj(det, std::string("item")), std::string("editable")), false);
        } else if (key == std::string("pl-editorial") || key == std::string("pl-mix")) {
            NT_VERIFY(!jObj(det, std::string("item")).contains(std::string("editable")));
        } else {
            NT_COMPARE(jBool(jObj(det, std::string("item")), std::string("editable")), true);
        }
        NT_COMPARE(listObserved().size(), 1);
    }

    // 2. Playing a transient community playlist still works without an observed entry.
    const auto commDet = openDetail(std::string("playlist"), std::string("pl-community"), std::string("playlist"));
    NT_VERIFY(jBool(commDet, std::string("ok")));
    const std::int64_t commSerial = jInt64(commDet, std::string("serial"), 0);
    NT_VERIFY(commSerial > 0);
    const auto playComm = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("serial"), commSerial},
        {std::string("action"), std::string("play_now")},
        {std::string("detail"), true},
        {std::string("rows"), Json::array({0})},
        {std::string("with_continuation"), false},
        {std::string("placement"), std::string("replace")},
    });
    NT_VERIFY2(jBool(playComm, std::string("ok")), std::string(jDump(playComm)).c_str());
    const auto qTracks = jArr(admin.request(std::string("queue")), std::string("tracks"));
    NT_COMPARE(qTracks.size(), 1);
    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("path")), ("muzaiten-ext:" + extId + "/c-1"));
    NT_COMPARE(listObserved().size(), 1);

    // 3. Explicit save validates route, serial, independent type, and playlist kind.
    NT_COMPARE(jStr(admin.request(std::string("observed-playlists"), {
        {std::string("action"), std::string("save")},
        {std::string("route_id"), routeId},
        {std::string("serial"), commSerial + 99},
    }), std::string("code")), std::string("stale-precondition"));
    NT_COMPARE(jStr(admin.request(std::string("observed-playlists"), {
        {std::string("action"), std::string("save")},
        {std::string("route_id"), routeId},
        {std::string("serial"), commSerial},
        {std::string("independent"), std::string("yes")},
    }), std::string("code")), std::string("invalid-request"));
    NT_COMPARE(jBool(admin.request(std::string("observed-playlists"), {
        {std::string("action"), std::string("save")},
        {std::string("route_id"), nt::randomUuid()},
    }), std::string("route_closed")), true);

    const auto albDet = openDetail(std::string("release"), std::string("alb-1"), std::string("release"));
    NT_VERIFY(jBool(albDet, std::string("ok")));
    NT_COMPARE(jStr(admin.request(std::string("observed-playlists"), {
        {std::string("action"), std::string("save")},
        {std::string("route_id"), routeId},
        {std::string("serial"), jVal(albDet, std::string("serial"))},
    }), std::string("code")), std::string("invalid-request"));

    // Save community playlist as an independent local copy (default independent: true).
    const auto commDet2 = openDetail(std::string("playlist"), std::string("pl-community"), std::string("playlist"));
    NT_VERIFY(jBool(commDet2, std::string("ok")));
    const std::int64_t commSerial2 = jInt64(commDet2, std::string("serial"), 0);
    const auto savedCopy = admin.request(std::string("observed-playlists"), {
        {std::string("action"), std::string("save")},
        {std::string("route_id"), routeId},
        {std::string("serial"), commSerial2},
    });
    NT_VERIFY2(jBool(savedCopy, std::string("ok")), std::string(jDump(savedCopy)).c_str());
    NT_COMPARE(jBool(savedCopy, std::string("independent")), true);
    NT_COMPARE(jBool(savedCopy, std::string("local")), true);
    NT_COMPARE(jStr(savedCopy, std::string("title")), std::string("Community List"));
    NT_COMPARE(jInt(savedCopy, std::string("count")), 1);
    NT_COMPARE(listObserved().size(), 2);

    // Reopening the community playlist stays transient (independent copy does not bind to it).
    const auto commReopen = openDetail(std::string("playlist"), std::string("pl-community"), std::string("playlist"));
    NT_VERIFY(jBool(commReopen, std::string("ok")));
    NT_VERIFY(jStr(commReopen, std::string("observed_revision")).empty());
    NT_COMPARE(listObserved().size(), 2);

    // 4. Owned editable finite playlist auto-observes locally and exposes editable: true.
    const auto ownedDet = openDetail(std::string("playlist"), std::string("pl-owned"), std::string("playlist"));
    NT_VERIFY(jBool(ownedDet, std::string("ok")));
    NT_COMPARE(jBool(jObj(ownedDet, std::string("item")), std::string("editable")), true);
    NT_VERIFY(!jStr(ownedDet, std::string("observed_revision")).empty());
    NT_COMPARE(listObserved().size(), 3);

    // 5. Reopening a previously saved playlist refreshes it even when editable is false.
    const auto existingDet = openDetail(std::string("playlist"), std::string("pl-existing"), std::string("playlist"));
    NT_VERIFY(jBool(existingDet, std::string("ok")));
    const std::string refreshedRev = jStr(existingDet, std::string("observed_revision"));
    NT_VERIFY(!refreshedRev.empty());
    NT_VERIFY(refreshedRev != existingRev);
    const auto refreshedRead = admin.request(std::string("observed-playlists"), {
        {std::string("action"), std::string("read")},
        {std::string("id"), existingId},
    });
    NT_VERIFY(jBool(refreshedRead, std::string("ok")));
    NT_COMPARE(jInt(refreshedRead, std::string("count")), 2);
    NT_COMPARE(listObserved().size(), 3);

    admin.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::remotePlaylistCreateSyncCoreIndependentAndQueueDecoupling()
{
    const auto ok = [](const Json &r) { return jBool(r, std::string("ok")); };

    RuntimeFixture fx;
    NT_VERIFY2(fx.seedCore(), "Failed to seed Core profile");

    const std::string extId = std::string("fixture.ipc.plwrite");
    const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(manifestDir.path()));
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("ipc_plwrite_helper.py"));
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

occ_seq = 10
rev_seq = 1
playlists = {
    "remote-1": {
        "title": "Remote Mix",
        "editable": True,
        "revision": "rev-1",
        "ordering": "manual",
        "items": [
            {"item": "trk-a", "occurrence_key": "occ-1", "title": "Song A", "artist": "Art A", "duration_ms": 180000},
            {"item": "trk-b", "occurrence_key": "occ-2", "title": "Song B", "artist": "Art B", "duration_ms": 190000},
            {"item": "trk-c", "occurrence_key": "occ-3", "title": "Song C", "artist": "Art C", "duration_ms": 200000},
        ],
    }
}

def cat_track(key, title, occ=None):
    row = {
        "ref": {"service": "wsvc", "item": "recording", "key": key},
        "subject_kind": "recording",
        "scope": "account",
        "fields": {"title": title, "credits": [{"name": "Artist"}], "duration_ms": 180000},
        "listing": {"service": "wsvc", "item": "recording", "key": key, "scope": "account", "playable": True},
    }
    if occ:
        row["occurrence_key"] = occ
    return row

PL_ROOT = {
    "ref": {"service": "wsvc", "item": "playlist", "key": "remote-1"},
    "subject_kind": "playlist",
    "scope": "account",
    "editable": True,
    "fields": {"title": "Remote Mix"},
}

PARTIAL_ROOT = {
    "ref": {"service": "wsvc", "item": "playlist", "key": "remote-partial"},
    "subject_kind": "playlist",
    "scope": "account",
    "editable": True,
    "fields": {"title": "Partial List"},
}

playlists["remote-partial"] = {
    "title": "Partial List",
    "editable": True,
    "revision": "prev-1",
    "ordering": "manual",
    "items": [
        {"item": "trk-a", "occurrence_key": "pocc-1", "title": "Song A", "artist": "Art A", "duration_ms": 180000},
        {"item": "trk-b", "occurrence_key": "pocc-2", "title": "Song B", "artist": "Art B", "duration_ms": 190000},
    ],
}

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.plwrite", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-writer", "name": "Writer Account"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "media.resolve", "actions", "playlists.write"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            reply(msg["id"], **context, items=[PL_ROOT, PARTIAL_ROOT, cat_track("trk-d", "Song D")], next=None, total_count=3)
        elif method == "catalogue.detail":
            ref = params.get("ref") or {}
            if ref.get("key") == "remote-1":
                pl = playlists["remote-1"]
                items = [cat_track(it["item"], it["title"], it["occurrence_key"]) for it in pl["items"]]
                reply(msg["id"], **context, item=PL_ROOT, items=items, next=None,
                      collection_kind="finite", ordering=pl["ordering"], total_count=len(items))
            elif ref.get("key") == "remote-partial":
                reply(msg["id"], **context, item=PARTIAL_ROOT,
                      items=[cat_track("trk-a", "Song A", "pocc-1")],
                      next="page-2", collection_kind="finite", ordering="manual", total_count=2)
            else:
                send("reply", id=msg["id"], error=dict(context, code="not_found"))
        elif method == "playlists.list":
            rows = [{"id": pid, "title": pl["title"], "item_count": len(pl["items"]),
                     "editable": pl["editable"], "revision": pl["revision"]}
                    for pid, pl in playlists.items()]
            reply(msg["id"], **context, playlists=rows, next=None)
        elif method == "playlists.read":
            pid = params.get("playlist_id", "")
            pl = playlists.get(pid)
            if not pl:
                send("reply", id=msg["id"], error=dict(context, code="playlist_not_found"))
            else:
                reply(msg["id"], **context, playlist_id=pid, title=pl["title"], revision=pl["revision"],
                      editable=pl["editable"], complete=True, collection_kind="finite",
                      ordering=pl["ordering"], available_orderings=["manual"],
                      total_count=len(pl["items"]), items=pl["items"], next=None)
        elif method == "playlists.apply_diff":
            ops = params.get("ops") or []
            pid = params.get("playlist_id", "")
            expected_rev = params.get("expected_revision", "")
            if ops and ops[0].get("op") == "create":
                rev_seq += 1
                new_pid = f"created-{rev_seq}"
                items = []
                for raw in ops[0].get("items") or []:
                    occ_seq += 1
                    items.append({"item": raw, "occurrence_key": f"occ-{occ_seq}",
                                  "title": f"Song {raw}", "artist": "Art", "duration_ms": 180000})
                rev = f"rev-{rev_seq}"
                playlists[new_pid] = {
                    "title": ops[0].get("title", "Untitled"),
                    "description": ops[0].get("description", ""),
                    "editable": True,
                    "revision": rev,
                    "ordering": "manual",
                    "items": items,
                }
                reply(msg["id"], **context, playlist_id=new_pid, revision=rev,
                      occurrence_keys=[{"item": it["item"], "occurrence_key": it["occurrence_key"]} for it in items])
                continue
            pl = playlists.get(pid)
            if not pl:
                send("reply", id=msg["id"], error=dict(context, code="playlist_not_found"))
                continue
            if expected_rev and expected_rev != pl["revision"]:
                send("reply", id=msg["id"], error=dict(context, code="revision_conflict"))
                continue
            items = list(pl["items"])
            for op in ops:
                op_kind = op.get("op")
                if op_kind == "rename":
                    pl["title"] = op.get("title", pl["title"])
                elif op_kind == "remove":
                    occ = op.get("occurrence_key", "")
                    items = [it for it in items if it["occurrence_key"] != occ]
                elif op_kind == "add":
                    occ_seq += 1
                    it_id = op["item"]
                    items.append({"item": it_id, "occurrence_key": f"occ-{occ_seq}",
                                  "title": f"Song {it_id}", "artist": "Art", "duration_ms": 180000})
                elif op_kind == "move_before":
                    occ = op.get("occurrence_key", "")
                    before = op.get("before_occurrence_key", "")
                    moving = [it for it in items if it["occurrence_key"] == occ]
                    rest = [it for it in items if it["occurrence_key"] != occ]
                    if moving:
                        idx = next((i for i, it in enumerate(rest) if it["occurrence_key"] == before), len(rest)) if before else len(rest)
                        rest[idx:idx] = moving
                        items = rest
                elif op_kind == "set_ordering":
                    pl["ordering"] = op.get("ordering", pl["ordering"])
            rev_seq += 1
            pl["items"] = items
            pl["revision"] = f"rev-{rev_seq}"
            reply(msg["id"], **context, playlist_id=pid, revision=pl["revision"],
                  occurrence_keys=[{"item": it["item"], "occurrence_key": it["occurrence_key"]} for it in items])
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
            {std::string("name"), std::string("Fixture Writer Ext")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("media.resolve"), std::string("actions"), std::string("playlists.write")})},
            {std::string("services"), Json::array({std::string("wsvc")})},
            {std::string("service_items"), Json::object({
                {std::string("recording"), Json::object({{std::string("service"), std::string("wsvc")}, {std::string("item"), std::string("recording")}, {std::string("playable"), true}})},
                {std::string("playlist"), Json::object({{std::string("service"), std::string("wsvc")}, {std::string("item"), std::string("playlist")}})},
            })},
            {std::string("destinations"), Json::array({Json::object({{std::string("id"), std::string("home")}, {std::string("label"), std::string("Home")}})})},
        };
        LocalFile mf(manifestDir.filePath(extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    NT_VERIFY2(fx.start(), "Failed to start Core runtime");
    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(ok(admin.request(std::string("hello"), {{std::string("client_id"), std::string("plwrite-test")}, {std::string("access_tier"), std::string("admin")}})));
    NT_VERIFY(ok(admin.request(std::string("library-scan-start"))));
    NT_VERIFY(nt::waitFor([&] {
        const auto st = admin.request(std::string("library-scan-status"));
        return ok(st) && !jBool(st, std::string("running")) && jVal(st, std::string("last_outcome")).is_object();
    }, 15000));
    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY(ok(admin.request(std::string("extensions-enable"), {{std::string("id"), extId}})));
    NT_VERIFY(ok(admin.request(std::string("extensions-connect"), {{std::string("id"), extId}})));
    NT_VERIFY2(waitForExtensionCatalogueReady(admin, extId), "Writer extension not ready");

    // Open catalogue and observe both remote-1 (complete) and remote-partial (incomplete).
    const Json openRep = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), extId}, {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(ok(openRep));
    const std::string routeId = jStr(openRep, std::string("route_id"));
    const Json pageRep = admin.request(std::string("extension-catalogue-browse"), {
        {std::string("route_id"), routeId}, {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(ok(pageRep));
    const std::string connId = jStr(jObj(pageRep, std::string("session")), std::string("connection_id"));
    NT_VERIFY(!connId.empty());

    NT_VERIFY(ok(admin.request(std::string("extension-catalogue-detail"), {
        {std::string("route_id"), routeId}, {std::string("kind"), std::string("playlist")},
        {std::string("service"), std::string("wsvc")}, {std::string("item"), std::string("playlist")}, {std::string("key"), std::string("remote-1")},
    })));
    NT_VERIFY(ok(admin.request(std::string("extension-catalogue-detail"), {
        {std::string("route_id"), routeId}, {std::string("kind"), std::string("playlist")},
        {std::string("service"), std::string("wsvc")}, {std::string("item"), std::string("playlist")}, {std::string("key"), std::string("remote-partial")},
    })));

    std::string obsCompleteId, obsPartialId;
    for (const auto &v : jArr(admin.request(std::string("observed-playlists"), {{std::string("action"), std::string("list")}}), std::string("playlists"))) {
        const auto obj = asObj(v);
        if (jStr(obj, std::string("key")) == "remote-1") obsCompleteId = jStr(obj, std::string("id"));
        if (jStr(obj, std::string("key")) == "remote-partial") obsPartialId = jStr(obj, std::string("id"));
    }
    NT_VERIFY(!obsCompleteId.empty() && !obsPartialId.empty());

    // 1. Standalone upstream playlist creation (empty and explicit items) with review -> commit -> observed readback.
    const Json standDest = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("destinations")}, {std::string("standalone"), true},
    });
    NT_VERIFY2(ok(standDest), std::string(jDump(standDest)).c_str());
    NT_COMPARE(jArr(standDest, std::string("destinations")).size(), 1);
    NT_COMPARE(jBool(standDest, std::string("queue_bound")), false);

    const Json createRev = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("review")}, {std::string("extension"), extId}, {std::string("connection"), connId},
        {std::string("mode"), std::string("create")}, {std::string("remote_playlist"), std::string{}},
        {std::string("title"), std::string("Brand New Upstream")}, {std::string("description"), std::string("Created via review")},
        {std::string("items"), Json::array({
            std::string("trk-a"),
            Json::object({{std::string("path"), fx.track1Path}}), // local file -> skipped transparently
            ("muzaiten-ext:" + extId + "/trk-d"),
        })},
    });
    NT_VERIFY2(ok(createRev), std::string(jDump(createRev)).c_str());
    NT_COMPARE(jBool(createRev, std::string("create")), true);
    NT_COMPARE(jStr(createRev, std::string("title")), std::string("Brand New Upstream"));
    NT_COMPARE(jStr(createRev, std::string("description")), std::string("Created via review"));
    NT_COMPARE(jInt(createRev, std::string("add_count")), 2);
    NT_COMPARE(jInt(createRev, std::string("skipped_count")), 1);
    NT_COMPARE(jArr(createRev, std::string("items")).size(), 2);
    NT_VERIFY(!jStr(createRev, std::string("review_token")).empty());

    // Unconfirmed commit must be refused; confirmed commit creates and observes locally!
    NT_VERIFY(!ok(admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("commit")}, {std::string("review_token"), jVal(createRev, std::string("review_token"))},
    })));
    const Json createCommit = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("commit")}, {std::string("review_token"), jVal(createRev, std::string("review_token"))}, {std::string("confirmed"), true},
    });
    NT_VERIFY2(ok(createCommit), std::string(jDump(createCommit)).c_str());
    NT_COMPARE(jBool(createCommit, std::string("verified")), true);
    NT_COMPARE(jBool(createCommit, std::string("create")), true);
    NT_COMPARE(jInt(createCommit, std::string("count")), 2);
    const std::string createdObsId = jStr(createCommit, std::string("observed_id"));
    NT_VERIFY(!createdObsId.empty());
    const Json createdObs = admin.request(std::string("observed-playlists"), {
        {std::string("action"), std::string("read")}, {std::string("id"), createdObsId},
    });
    NT_VERIFY(ok(createdObs));
    NT_COMPARE(jStr(createdObs, std::string("title")), std::string("Brand New Upstream"));
    NT_COMPARE(jBool(createdObs, std::string("complete")), true);
    NT_COMPARE(jArr(createdObs, std::string("items")).size(), 2);

    // 2. Post-local-commit unified sync: edit observed playlist -> commit locally (hunks become empty!)
    //    -> bump live Queue revision (must NOT cause stale-precondition!) -> sync review + commit!
    auto d = admin.request(std::string("observed-diff"), {{std::string("id"), obsCompleteId}});
    NT_VERIFY(ok(d));
    // Remove Song B (index 1) and rename to "Synced Mix".
    d = admin.request(std::string("observed-diff"), {
        {std::string("action"), std::string("remove")}, {std::string("id"), obsCompleteId}, {std::string("diff_token"), jVal(d, std::string("diff_token"))}, {std::string("index"), 1},
    });
    NT_VERIFY(ok(d));
    d = admin.request(std::string("observed-diff"), {
        {std::string("action"), std::string("rename")}, {std::string("id"), obsCompleteId}, {std::string("diff_token"), jVal(d, std::string("diff_token"))}, {std::string("name"), std::string("Synced Mix")},
    });
    NT_VERIFY(ok(d));
    d = admin.request(std::string("observed-diff"), {
        {std::string("action"), std::string("add")}, {std::string("id"), obsCompleteId},
        {std::string("items"), Json::array({Json::object({
            {std::string("path"), ("muzaiten-ext:" + extId + "/trk-d")},
            {std::string("extension_connection_id"), connId},
            {std::string("title"), std::string("Song D")},
        })})},
    });
    NT_VERIFY(ok(d));
    Json allHunks = Json::array();
    for (const auto &v : jArr(d, std::string("hunks"))) allHunks.push_back(jVal(asObj(v), std::string("id")));
    NT_COMPARE(allHunks.size(), 3);
    // Commit locally! Afterwards hunks is EMPTY.
    d = admin.request(std::string("observed-diff"), {
        {std::string("action"), std::string("apply")}, {std::string("id"), obsCompleteId},
        {std::string("diff_token"), jVal(d, std::string("diff_token"))}, {std::string("hunk_ids"), allHunks},
    });
    NT_VERIFY2(ok(d), std::string(jDump(d)).c_str());
    NT_VERIFY(jArr(d, std::string("hunks")).empty());

    // Start sync review with empty hunk_ids after local commit.
    const Json syncReview = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("review")}, {std::string("observed_id"), obsCompleteId},
        {std::string("extension"), extId}, {std::string("connection"), connId},
        {std::string("remote_playlist"), std::string("remote-1")}, {std::string("mode"), std::string("sync")},
        {std::string("diff_token"), jVal(d, std::string("diff_token"))}, {std::string("hunk_ids"), Json::array()},
    });
    NT_VERIFY2(ok(syncReview), std::string(jDump(syncReview)).c_str());
    NT_COMPARE(jStr(syncReview, std::string("mode")), std::string("sync"));
    NT_COMPARE(jInt(syncReview, std::string("removed")), 1);
    NT_COMPARE(jInt(syncReview, std::string("added")), 1);
    NT_COMPARE(jStr(syncReview, std::string("new_title")), std::string("Synced Mix"));
    NT_COMPARE(jBool(syncReview, std::string("queue_bound")), false);
    NT_COMPARE(jBool(syncReview, std::string("can_commit")), true);

    // Mutate the live Queue (bumping queueRevision!) while standalone observed review is open!
    NT_VERIFY(ok(admin.request(std::string("queue-append"), {{std::string("paths"), Json::array({fx.track1Path})}})));
    NT_VERIFY(ok(admin.request(std::string("queue-append"), {{std::string("paths"), Json::array({fx.track2Path})}})));

    // Commit MUST succeed without stale-precondition!
    const Json syncCommit = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("commit")}, {std::string("review_id"), jVal(syncReview, std::string("review_id"))}, {std::string("confirmed"), true},
    });
    NT_VERIFY2(ok(syncCommit), std::string(jDump(syncCommit)).c_str());
    NT_COMPARE(jBool(syncCommit, std::string("verified")), true);
    NT_COMPARE(jStr(syncCommit, std::string("title")), std::string("Synced Mix"));
    NT_COMPARE(jInt(syncCommit, std::string("removed")), 1);
    NT_COMPARE(jInt(syncCommit, std::string("added")), 1);
    NT_COMPARE(jInt(syncCommit, std::string("count")), 3);
    NT_COMPARE(jBool(syncCommit, std::string("draft_reconciled")), true);

    // 3. Partial observed playlist: allowed in destinations and review, NEVER generates removals!
    const Json partialDest = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("destinations")}, {std::string("observed_id"), obsPartialId},
    });
    NT_VERIFY2(ok(partialDest), std::string(jDump(partialDest)).c_str());
    NT_COMPARE(jArr(partialDest, std::string("destinations")).size(), 1);
    NT_COMPARE(jBool(partialDest, std::string("source_complete")), false);
    const Json partialSyncRev = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("review")}, {std::string("observed_id"), obsPartialId},
        {std::string("extension"), extId}, {std::string("connection"), connId},
        {std::string("remote_playlist"), std::string("remote-partial")}, {std::string("mode"), std::string("sync")},
    });
    NT_VERIFY2(ok(partialSyncRev), std::string(jDump(partialSyncRev)).c_str());
    NT_COMPARE(jInt(partialSyncRev, std::string("removed")), 0);
    NT_COMPARE(jBool(partialSyncRev, std::string("partial_source")), true);

    // 4. Independent observed copy (`independent: true`) unlocked for destinations, list, and create/push!
    const auto baseForFork = admin.request(std::string("observed-diff"), {{std::string("id"), obsCompleteId}});
    const auto forked = admin.request(std::string("observed-diff"), {
        {std::string("action"), std::string("fork")}, {std::string("id"), obsCompleteId},
        {std::string("diff_token"), jVal(baseForFork, std::string("diff_token"))}, {std::string("name"), std::string("Independent Copy")},
    });
    NT_VERIFY2(ok(forked), std::string(jDump(forked)).c_str());
    const std::string indepId = jStr(forked, std::string("id"));
    NT_VERIFY(!indepId.empty() && jBool(forked, std::string("independent")));

    const Json indepDest = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("destinations")}, {std::string("observed_id"), indepId},
    });
    NT_VERIFY2(ok(indepDest), std::string(jDump(indepDest)).c_str());
    NT_COMPARE(jArr(indepDest, std::string("destinations")).size(), 1);
    NT_COMPARE(jBool(indepDest, std::string("source_independent")), true);

    const Json indepList = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("list")}, {std::string("observed_id"), indepId},
        {std::string("extension"), extId}, {std::string("connection"), connId},
    });
    NT_VERIFY2(ok(indepList), std::string(jDump(indepList)).c_str());
    // Not pinned to a single remote playlist!
    NT_VERIFY(jArr(indepList, std::string("playlists")).size() >= 3);

    const Json indepCreateRev = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("review")}, {std::string("observed_id"), indepId},
        {std::string("extension"), extId}, {std::string("connection"), connId},
        {std::string("mode"), std::string("create")}, {std::string("title"), std::string("From Independent Copy")},
    });
    NT_VERIFY2(ok(indepCreateRev), std::string(jDump(indepCreateRev)).c_str());
    NT_COMPARE(jInt(indepCreateRev, std::string("add_count")), 3);
    const Json indepCreateCommit = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("commit")}, {std::string("review_id"), jVal(indepCreateRev, std::string("review_id"))}, {std::string("confirmed"), true},
    });
    NT_VERIFY2(ok(indepCreateCommit), std::string(jDump(indepCreateCommit)).c_str());
    NT_COMPARE(jBool(indepCreateCommit, std::string("verified")), true);
    NT_COMPARE(jInt(indepCreateCommit, std::string("count")), 3);

    // 5. Core playlist (`core_playlist_id`) with mixed local + extension tracks pushed to a new remote playlist
    //    AND synced to an existing remote playlist, surviving unrelated live Queue edits!
    const Json coreCreated = admin.request(std::string("playlist-create"), {
        {std::string("name"), std::string("Core Mixed List")},
        {std::string("items"), Json::array({
            Json::object({{std::string("path"), fx.track1Path}}),
            Json::object({{std::string("path"), ("muzaiten-ext:" + extId + "/trk-a")}, {std::string("extension_connection_id"), connId}, {std::string("title"), std::string("Song A")}}),
            Json::object({{std::string("path"), ("muzaiten-ext:" + extId + "/trk-d")}, {std::string("extension_connection_id"), connId}, {std::string("title"), std::string("Song D")}}),
        })},
    });
    NT_VERIFY2(ok(coreCreated), std::string(jDump(coreCreated)).c_str());
    const std::string corePlId = jStr(coreCreated, std::string("core_id"));
    NT_VERIFY(!corePlId.empty());

    const Json coreDest = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("destinations")}, {std::string("core_playlist_id"), corePlId},
    });
    NT_VERIFY2(ok(coreDest), std::string(jDump(coreDest)).c_str());
    NT_COMPARE(jArr(coreDest, std::string("destinations")).size(), 1);
    NT_COMPARE(jStr(coreDest, std::string("source_title")), std::string("Core Mixed List"));
    NT_COMPARE(jBool(coreDest, std::string("queue_bound")), false);

    const Json coreCreateRev = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("review")}, {std::string("core_playlist_id"), corePlId},
        {std::string("extension"), extId}, {std::string("connection"), connId},
        {std::string("mode"), std::string("create")}, {std::string("title"), std::string("Core Exported Upstream")},
    });
    NT_VERIFY2(ok(coreCreateRev), std::string(jDump(coreCreateRev)).c_str());
    NT_COMPARE(jInt(coreCreateRev, std::string("add_count")), 2);
    NT_COMPARE(jInt(coreCreateRev, std::string("skipped_count")), 1);

    // Bump live Queue revision again before committing Core playlist create!
    NT_VERIFY(ok(admin.request(std::string("queue-clear"))));
    const Json coreCreateCommit = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("commit")}, {std::string("review_id"), jVal(coreCreateRev, std::string("review_id"))}, {std::string("confirmed"), true},
    });
    NT_VERIFY2(ok(coreCreateCommit), std::string(jDump(coreCreateCommit)).c_str());
    NT_COMPARE(jBool(coreCreateCommit, std::string("verified")), true);
    NT_COMPARE(jInt(coreCreateCommit, std::string("count")), 2);

    // Also sync Core playlist into an existing remote playlist (`remote-partial`).
    const Json coreSyncRev = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("review")}, {std::string("core_playlist_id"), corePlId},
        {std::string("extension"), extId}, {std::string("connection"), connId},
        {std::string("remote_playlist"), std::string("remote-partial")}, {std::string("mode"), std::string("sync")},
    });
    NT_VERIFY2(ok(coreSyncRev), std::string(jDump(coreSyncRev)).c_str());
    NT_COMPARE(jInt(coreSyncRev, std::string("added")), 1);
    NT_COMPARE(jInt(coreSyncRev, std::string("removed")), 1);
    NT_COMPARE(jInt(coreSyncRev, std::string("skipped")), 1);
    NT_COMPARE(jStr(coreSyncRev, std::string("new_title")), std::string("Core Mixed List"));
    const Json coreSyncCommit = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("commit")}, {std::string("review_id"), jVal(coreSyncRev, std::string("review_id"))}, {std::string("confirmed"), true},
    });
    NT_VERIFY2(ok(coreSyncCommit), std::string(jDump(coreSyncCommit)).c_str());
    NT_COMPARE(jBool(coreSyncCommit, std::string("verified")), true);
    NT_COMPARE(jStr(coreSyncCommit, std::string("title")), std::string("Core Mixed List"));
    NT_COMPARE(jInt(coreSyncCommit, std::string("count")), 2);

    admin.close();
    fx.stop();
}

void RuntimeIpcV2Test::accountAvatarProtocolCachingAndRetirement()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(manifestDir.path()));

    const std::string extId = std::string("fixture.ipc.acctavatar");
    const std::string noAcctExtId = std::string("fixture.ipc.noacct");
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("ipc_acct_avatar_helper.py"));
    const std::string noAcctHelperPath = joinPath(fx.tempDir.path(), std::string("ipc_noacct_helper.py"));
    const std::string fetchLogPath = joinPath(fx.tempDir.path(), std::string("avatar_fetch.log"));

    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/python3
import hashlib, json, os, pathlib, struct, sys, zlib

LOG_PATH = pathlib.Path(%1)

def make_png(w, h, r, g, b):
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
    rows = b"".join(b"\x00" + bytes([r, g, b, 255]) * w for _ in range(h))
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b"")

AVATARS = {
    "av-status-1": make_png(64, 64, 40, 120, 210),
    "av-1": make_png(64, 64, 200, 80, 60),
    "av-2": make_png(64, 64, 60, 180, 90),
}

def desc(ref):
    raw = AVATARS[ref]
    return {"ref": ref, "sha256": hashlib.sha256(raw).hexdigest(), "width": 64, "height": 64}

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
    if not line.strip():
        continue
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.acctavatar", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-main", "name": "Avatar Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            send("notify", name="status", data=dict(
                context, capability="catalogue", state="ready",
                account_label="Alice Status", account_handle="@alice",
                account_avatar=desc("av-status-1")))
            send("notify", name="status", data=dict(context, capability="resource.fetch", state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "accounts.list":
            reply(msg["id"], **context,
                  active_avatar=desc("av-1"),
                  accounts=[
                      {"id": "acct-1", "label": "Alice One", "handle": "@alice1", "active": True, "avatar": desc("av-1")},
                      {"id": "acct-2", "label": "Brand Studio", "handle": "@brand", "active": False, "is_brand": True, "avatar": desc("av-2")},
                      {"id": "acct-3", "label": "No Avatar", "handle": "@plain", "active": False},
                  ])
        elif method == "accounts.switch":
            aid = params.get("account_id", "")
            if aid == "acct-2":
                reply(msg["id"], **context, account_label="Brand Studio", account_handle="@brand",
                      account_avatar=desc("av-2"))
            elif aid == "acct-3":
                reply(msg["id"], **context, account_label="No Avatar", account_handle="@plain")
            else:
                reply(msg["id"], **context, account_label="Alice One", account_handle="@alice1",
                      account_avatar=desc("av-1"))
        elif method == "resource.fetch":
            ticket = params.get("ticket", "")
            ref = params.get("ref", "")
            if ref not in AVATARS:
                send("reply", id=msg["id"], error=dict(context, code="not_found", message="Unknown avatar"))
                continue
            png = AVATARS[ref]
            cache_dir = pathlib.Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
            rel = f"staged/{ticket}.png"
            full = cache_dir / rel
            full.parent.mkdir(parents=True, exist_ok=True)
            full.write_bytes(png)
            staged[ticket] = full
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"fetch:{ref}:target_side={params.get('target_side')}\n")
            reply(msg["id"], **context, ticket=ticket, path=rel, mime="image/png",
                  size=len(png), sha256=hashlib.sha256(png).hexdigest())
        elif method == "resource.consumed":
            ticket = params.get("ticket", "")
            p = staged.pop(ticket, None)
            if p is not None:
                p.unlink(missing_ok=True)
            reply(msg["id"], **context, ticket=ticket, released=True)
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unknown_method"))
)PY"); script = fmtArg1(script, jsonStringInner(fetchLogPath));
        NT_COMPARE(py.write(script), script.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        LocalFile py(noAcctHelperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/python3
import json, sys
for line in sys.stdin:
    if not line.strip():
        continue
    msg = json.loads(line)
    if msg["type"] == "hello":
        print(json.dumps({"v": 1, "type": "hello", "protocol_version": 1,
                          "extension": {"id": "fixture.ipc.noacct", "version": "1.0.0"},
                          "capabilities": msg["granted"]}), flush=True)
    elif msg["type"] == "request" and msg.get("method") == "shutdown":
        print(json.dumps({"v": 1, "type": "reply", "id": msg["id"], "result": {}}), flush=True)
        break
)PY");
        NT_COMPARE(py.write(script), script.size());
        py.close();
        NT_VERIFY(chmodFile(noAcctHelperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Avatar Fixture")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({
                std::string("connections"),
                std::string("catalogue"),
                std::string("resource.fetch"),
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
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), noAcctExtId},
            {std::string("name"), std::string("No Accounts Fixture")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), noAcctHelperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("catalogue")})},
            {std::string("destinations"), Json::array({Json::object({
                {std::string("id"), std::string("home")},
                {std::string("label"), std::string("Home")},
            })})},
        };
        LocalFile mf(manifestDir.filePath(noAcctExtId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("avatar-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), extId}}), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), noAcctExtId}}), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("extensions-connect"), {{std::string("id"), extId}}), std::string("ok")));
    NT_VERIFY2(waitForExtensionCatalogueReady(admin, extId), "Avatar fixture did not become ready");

    auto findExtStatus = [&](const std::string &id) -> Json {
        const Json st = admin.request(std::string("extensions-status"), {{std::string("id"), id}});
        const Json arr = jArr(st, std::string("extensions"));
        return arr.empty() ? Json::object() : asObj(arr.at(0));
    };

    // 1. Accountless extension omits account_avatar cleanly.
    const Json noAcctSt = findExtStatus(noAcctExtId);
    NT_VERIFY(!noAcctSt.empty());
    NT_VERIFY(!noAcctSt.contains(std::string("account_avatar")));
    NT_VERIFY(jArr(noAcctSt, std::string("connections")).empty());

    // 2. Status notification populates account_avatar on both extension status and connected connection.
    Json extSt = Json::object();
    NT_VERIFY(nt::waitFor([&] {
        extSt = findExtStatus(extId);
        return jStr(jObj(extSt, std::string("account_avatar")), std::string("ref"))
            == std::string("av-status-1");
    }, 5000));
    NT_COMPARE(jStr(extSt, std::string("account_label")), std::string("Alice Status"));
    const Json conns = jArr(extSt, std::string("connections"));
    NT_COMPARE(conns.size(), 1);
    const Json connObj = asObj(conns.at(0));
    const std::string connId = jStr(connObj, std::string("connection"));
    const std::int64_t connGen = jInt64(connObj, std::string("generation"), 0);
    NT_VERIFY(!connId.empty() && connGen > 0);
    NT_COMPARE(jStr(jObj(connObj, std::string("account_avatar")), std::string("ref")),
             std::string("av-status-1"));

    // 3. Unauthorized avatar ref is rejected without calling resource.fetch.
    const Json unauthRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("extension_id"), extId},
        {std::string("connection_id"), connId},
        {std::string("artwork_ref"), std::string("av-1")},
        {std::string("account_avatar"), true},
        {std::string("size"), 128},
        {std::string("delivery"), std::string("path")},
    }, 5000);
    NT_VERIFY(jBool(unauthRep, std::string("ok")));
    NT_COMPARE(jStr(unauthRep, std::string("status")), std::string("transient_missing"));
    NT_VERIFY(!nt::fileExists(fetchLogPath));

    // 4. Authorized status avatar fetches via resource.fetch (target_side=128) and caches in ArtworkStore.
    const Json statusAvRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("extension_id"), extId},
        {std::string("connection_id"), connId},
        {std::string("artwork_ref"), std::string("av-status-1")},
        {std::string("account_avatar"), true},
        {std::string("size"), 128},
        {std::string("delivery"), std::string("path")},
    }, 10000);
    NT_VERIFY2(jBool(statusAvRep, std::string("ok")),
             std::string(jDump(statusAvRep)).c_str());
    NT_COMPARE(jStr(statusAvRep, std::string("status")), std::string("ready"));
    NT_VERIFY(nt::fileExists(jStr(statusAvRep, std::string("path"))));

    auto readFetchLog = [&]() -> std::vector<std::string> {
        LocalFile f(fetchLogPath);
        if (!f.open(OpenReadOnly)) return {};
        return splitNonEmptyLines(f.readAll());
    };
    const std::vector<std::string> log1 = readFetchLog();
    NT_COMPARE(log1.size(), 1);
    NT_COMPARE(log1.at(0), std::string("fetch:av-status-1:target_side=128"));

    // Second resolve for same authorized avatar hits ArtworkStore cache without another resource.fetch.
    const Json statusAvWarm = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("extension_id"), extId},
        {std::string("connection_id"), connId},
        {std::string("artwork_ref"), std::string("av-status-1")},
        {std::string("account_avatar"), true},
        {std::string("size"), 128},
        {std::string("delivery"), std::string("path")},
    }, 5000);
    NT_COMPARE(jStr(statusAvWarm, std::string("status")), std::string("ready"));
    NT_COMPARE(readFetchLog().size(), 1);

    // 5. extension-accounts-list returns per-account avatar + top-level active_avatar, updates active status,
    // retires av-status-1, and authorizes both av-1 and av-2.
    const Json listRep = admin.request(std::string("extension-accounts-list"), {
        {std::string("extension_id"), extId},
    }, 10000);
    NT_VERIFY2(jBool(listRep, std::string("ok")),
             std::string(jDump(listRep)).c_str());
    NT_COMPARE(jStr(jObj(listRep, std::string("active_avatar")), std::string("ref")),
             std::string("av-1"));
    const Json accounts = jArr(listRep, std::string("accounts"));
    NT_COMPARE(accounts.size(), 3);
    NT_COMPARE(jStr(jObj(asObj(accounts.at(0)), std::string("avatar")), std::string("ref")),
             std::string("av-1"));
    NT_COMPARE(jStr(jObj(asObj(accounts.at(1)), std::string("avatar")), std::string("ref")),
             std::string("av-2"));
    NT_VERIFY(!asObj(accounts.at(2)).contains(std::string("avatar")));

    extSt = findExtStatus(extId);
    NT_COMPARE(jStr(jObj(extSt, std::string("account_avatar")), std::string("ref")),
             std::string("av-1"));

    // av-status-1 is now retired (not even warm cache reuse allowed).
    const Json retiredRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("extension_id"), extId},
        {std::string("connection_id"), connId},
        {std::string("artwork_ref"), std::string("av-status-1")},
        {std::string("account_avatar"), true},
        {std::string("size"), 128},
        {std::string("delivery"), std::string("path")},
    }, 5000);
    NT_COMPARE(jStr(retiredRep, std::string("status")), std::string("transient_missing"));

    // av-2 (listed non-active account) is authorized via artwork-sync too!
    const Json syncAv2Rep = admin.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 500},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("1:avatar-sync-av2")},
            {std::string("source"), std::string("extension")},
            {std::string("priority"), std::string("viewport")},
            {std::string("tier"), 128},
            {std::string("resident"), false},
            {std::string("extension_id"), extId},
            {std::string("connection_id"), connId},
            {std::string("artwork_ref"), std::string("av-2")},
            {std::string("account_avatar"), true},
        })})},
    }, 10000);
    NT_VERIFY2(jBool(syncAv2Rep, std::string("ok")),
             std::string(jDump(syncAv2Rep)).c_str());
    NT_VERIFY(nt::waitFor([&] {
        const Json check = admin.request(std::string("artwork-sync"), {
            {std::string("idle_ms"), 500},
            {std::string("items"), Json::array({Json::object({
                {std::string("key"), std::string("1:avatar-sync-av2")},
                {std::string("source"), std::string("extension")},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 128},
                {std::string("resident"), false},
                {std::string("extension_id"), extId},
                {std::string("connection_id"), connId},
                {std::string("artwork_ref"), std::string("av-2")},
                {std::string("account_avatar"), true},
            })})},
        }, 5000);
        const Json results = jArr(check, std::string("results"));
        return !results.empty()
            && jStr(asObj(results.at(0)), std::string("status")) == std::string("ready")
            && nt::fileExists(jStr(asObj(results.at(0)), std::string("path")));
    }, 10000));

    // Retired av-status-1 via artwork-sync also returns transient_missing immediately without resource.fetch.
    const Json syncRetiredRep = admin.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 500},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("2:avatar-sync-retired")},
            {std::string("source"), std::string("extension")},
            {std::string("priority"), std::string("viewport")},
            {std::string("tier"), 128},
            {std::string("resident"), false},
            {std::string("extension_id"), extId},
            {std::string("connection_id"), connId},
            {std::string("artwork_ref"), std::string("av-status-1")},
            {std::string("account_avatar"), true},
        })})},
    }, 5000);
    NT_VERIFY(jBool(syncRetiredRep, std::string("ok")));
    NT_COMPARE(jStr(asObj(jArr(syncRetiredRep, std::string("results")).at(0)), std::string("status")),
             std::string("transient_missing"));

    // 6. accounts.switch updates account_avatar, and switching to avatarless account clears it.
    const Json sw2Rep = admin.request(std::string("extension-account-switch"), {
        {std::string("extension_id"), extId},
        {std::string("account_id"), std::string("acct-2")},
    }, 10000);
    NT_VERIFY(jBool(sw2Rep, std::string("ok")));
    NT_COMPARE(jStr(jObj(sw2Rep, std::string("account_avatar")), std::string("ref")),
             std::string("av-2"));
    NT_COMPARE(jStr(jObj(findExtStatus(extId), std::string("account_avatar")), std::string("ref")),
             std::string("av-2"));

    const Json sw3Rep = admin.request(std::string("extension-account-switch"), {
        {std::string("extension_id"), extId},
        {std::string("account_id"), std::string("acct-3")},
    }, 10000);
    NT_VERIFY(jBool(sw3Rep, std::string("ok")));
    NT_VERIFY(!sw3Rep.contains(std::string("account_avatar")));
    NT_VERIFY(!findExtStatus(extId).contains(std::string("account_avatar")));

    // 7. Removing connection (disconnect/sign-out) retires all account avatar descriptors.
    NT_VERIFY(jBool(admin.request(std::string("extensions-remove-connection"), {
        {std::string("id"), extId},
        {std::string("connection"), connId},
        {std::string("generation"), connGen},
    }, 10000), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const Json st = findExtStatus(extId);
        return !st.contains(std::string("account_avatar"));
    }, 5000));
    const Json afterRemoveRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("extension_id"), extId},
        {std::string("connection_id"), connId},
        {std::string("artwork_ref"), std::string("av-2")},
        {std::string("account_avatar"), true},
        {std::string("size"), 128},
        {std::string("delivery"), std::string("path")},
    }, 5000);
    NT_COMPARE(jStr(afterRemoveRep, std::string("status")), std::string("transient_missing"));

    admin.close();
    fx.stop();
}

void RuntimeIpcV2Test::adminReadOnlyCommandsEmitNoDeltaOrWatermark()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(manifestDir.path()));

    const std::string extId = std::string("fixture.ipc.readonlyadmin");
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("ipc_readonly_admin_helper.py"));
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        py.write("#!/usr/bin/python3\nimport sys\nfor _ in sys.stdin:\n    pass\n");
        py.close();
        NT_VERIFY(py.setPermissions(0700));
    }
    {
        LocalFile mf(manifestDir.filePath(extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Read-Only Admin Fixture")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("catalogue")})},
            {std::string("destinations"), Json::array({Json::object({
                {std::string("id"), std::string("home")},
                {std::string("label"), std::string("Home")},
            })})},
            {std::string("settings"), Json::array({
                Json::object({
                    {std::string("key"), std::string("quality")},
                    {std::string("type"), std::string("choice")},
                    {std::string("label"), std::string("Quality")},
                    {std::string("default"), std::string("high")},
                    {std::string("options"), Json::array({
                        Json::object({{std::string("id"), std::string("high")}, {std::string("label"), std::string("High")}}),
                        Json::object({{std::string("id"), std::string("low")}, {std::string("label"), std::string("Low")}}),
                    })},
                }),
            })},
        };
        mf.write(jDump(manifest));
        mf.close();
    }

    NT_VERIFY2(fx.start(), "Failed to start runtime");
    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("readonly-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY(jBool(admin.request(std::string("subscribe")), std::string("ok")));

    // Capture baseline watermark after initial startup settles.
    const Json baseStatus = admin.request(std::string("status"));
    NT_VERIFY(jBool(baseStatus, std::string("ok")));
    const std::int64_t baseWatermark = jInt64(baseStatus, std::string("effect_watermark"), -1);
    NT_VERIFY(baseWatermark >= 0);

    // Drain any queued startup notifications before running pure read-only admin getters.
    (void)admin.waitForEvent([](const Json &) { return false; }, 120);
    admin.clearEvents();

    const Json settingsRep = admin.request(std::string("extension-settings-get"), {
        {std::string("extension_id"), extId},
    });
    NT_VERIFY2(jBool(settingsRep, std::string("ok")), std::string(jDump(settingsRep)).c_str());
    NT_COMPARE(jStr(settingsRep, std::string("extension_id")), extId);

    const Json mgmtRep = admin.request(std::string("extension-management-options"), {
        {std::string("id"), extId},
    });
    NT_VERIFY2(jBool(mgmtRep, std::string("ok")), std::string(jDump(mgmtRep)).c_str());

    const Json vaultRep = admin.request(std::string("extension-vault-status"));
    NT_VERIFY2(jBool(vaultRep, std::string("ok")), std::string(jDump(vaultRep)).c_str());

    const Json extStatusRep = admin.request(std::string("extensions-status"));
    NT_VERIFY2(jBool(extStatusRep, std::string("ok")), std::string(jDump(extStatusRep)).c_str());

    const Json semRep = admin.request(std::string("semantic-provider-status"));
    NT_VERIFY2(jBool(semRep, std::string("ok")), std::string(jDump(semRep)).c_str());

    const Json diagTelRep = admin.request(std::string("debug-telemetry-status"));
    NT_VERIFY2(jBool(diagTelRep, std::string("ok")), std::string(jDump(diagTelRep)).c_str());

    // Wait briefly to catch any asynchronous delta or milestone broadcasts.
    (void)admin.waitForEvent([](const Json &ev) {
        const std::string t = jStr(ev, std::string("type"));
        return t == std::string("delta") || t == std::string("milestone");
    }, 250);

    for (const Json &ev : admin.events()) {
        const std::string t = jStr(ev, std::string("type"));
        NT_VERIFY2(t != std::string("delta") && t != std::string("milestone"),
                 std::string(std::string("Unexpected event from read-only admin getters: ")
                            + std::string(jDump(ev))).c_str());
    }

    const Json afterStatus = admin.request(std::string("status"));
    NT_VERIFY(jBool(afterStatus, std::string("ok")));
    NT_COMPARE(jInt64(afterStatus, std::string("effect_watermark"), -1), baseWatermark);

    admin.close();
    fx.stop();
}

void RuntimeIpcV2Test::auditHardeningPolicyTierRoutesArtworkBackpressureAndDeferredRadio()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    fx.selectEndpoint();

    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorXdg = getEnvVal("XDG_RUNTIME_DIR");
    const auto restoreEnv = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorXdg.isNull()) ::unsetenv("XDG_RUNTIME_DIR");
        else setEnvStr("XDG_RUNTIME_DIR", priorXdg);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("XDG_RUNTIME_DIR", (fx.runDir));

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->m_runtimeIpcV2;
    NT_VERIFY(ipc != nullptr);

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("audit-admin")},
        {std::string("actor_id"), std::string("audit-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    JsonIpcClient diag;
    NT_VERIFY(diag.connectTo(fx.socketPath));
    NT_VERIFY(jBool(diag.request(std::string("hello"), {
        {std::string("client_id"), std::string("audit-diag")},
        {std::string("actor_id"), std::string("audit-diag")},
        {std::string("access_tier"), std::string("diagnostic")},
    }), std::string("ok")));

    JsonIpcClient semantic;
    NT_VERIFY(semantic.connectTo(fx.socketPath));
    NT_VERIFY(jBool(semantic.request(std::string("hello"), {
        {std::string("client_id"), std::string("audit-sem")},
        {std::string("actor_id"), std::string("audit-sem")},
        {std::string("access_tier"), std::string("semantic")},
    }), std::string("ok")));

    // 1. Integer args.tier in debug-telemetry-explain-artwork works and Diagnostic tier can read telemetry.
    const Json diagStatus = diag.request(std::string("debug-telemetry-status"));
    NT_VERIFY2(jBool(diagStatus, std::string("ok")),
             std::string(jDump(diagStatus)).c_str());
    const Json diagExplain = diag.request(std::string("debug-telemetry-explain-artwork"), {
        {std::string("view"), std::string("queue")},
        {std::string("tier"), 512},
    });
    NT_VERIFY2(jBool(diagExplain, std::string("ok")),
             std::string(jDump(diagExplain)).c_str());

    // 2. Access-tier policy boundaries for host filesystem inspection and arbitrary path scans.
    const Json diagLibFiles = diag.request(std::string("files-list"), {
        {std::string("mode"), std::string("library")},
        {std::string("directory"), fx.album1Dir},
    });
    NT_VERIFY(jBool(diagLibFiles, std::string("ok")));

    const Json diagSysFiles = diag.request(std::string("files-list"), {
        {std::string("mode"), std::string("system")},
        {std::string("directory"), fx.album1Dir},
    });
    NT_VERIFY(!jBool(diagSysFiles, std::string("ok")));
    NT_COMPARE(jStr(diagSysFiles, std::string("code")), std::string("unauthorized-tier"));

    const Json semSysFiles = semantic.request(std::string("files-list"), {
        {std::string("mode"), std::string("system")},
        {std::string("directory"), fx.album1Dir},
    });
    NT_VERIFY(!jBool(semSysFiles, std::string("ok")));
    NT_COMPARE(jStr(semSysFiles, std::string("code")), std::string("unauthorized-tier"));

    const Json semRootScan = semantic.request(std::string("library-scan-start"), {
        {std::string("root"), fx.album1Dir},
    });
    NT_VERIFY(!jBool(semRootScan, std::string("ok")));
    NT_COMPARE(jStr(semRootScan, std::string("code")), std::string("unauthorized-tier"));

    const Json semImportDir = semantic.request(std::string("files-import-directory"), {
        {std::string("directory"), fx.album1Dir},
    });
    NT_VERIFY(!jBool(semImportDir, std::string("ok")));
    NT_COMPARE(jStr(semImportDir, std::string("code")), std::string("unauthorized-tier"));

    // 3. playlist-export blocks paths inside profile storage and symlink targets.
    const Json createdPl = admin.request(std::string("playlist-create"), {
        {std::string("name"), std::string("Audit Export Test")},
    });
    NT_VERIFY2(jBool(createdPl, std::string("ok")),
             std::string(jDump(createdPl)).c_str());
    const std::int64_t plId = jInt64(createdPl, std::string("id"), 0);
    NT_VERIFY(plId > 0);

    const std::string insideProfile = joinPath(fx.dataDir, std::string("escaped.csv"));
    const Json expProfile = admin.request(std::string("playlist-export"), {
        {std::string("id"), plId},
        {std::string("path"), insideProfile},
        {std::string("format"), std::string("csv")},
    });
    NT_VERIFY(!jBool(expProfile, std::string("ok")));
    NT_COMPARE(jStr(expProfile, std::string("code")), std::string("invalid-request"));
    NT_VERIFY(!nt::fileExists(insideProfile));

    const std::string realTarget = joinPath(fx.tempDir.path(), std::string("real-target.csv"));
    const std::string symlinkDest = joinPath(fx.tempDir.path(), std::string("link-export.csv"));
    NT_COMPARE(::symlink((realTarget).c_str(),
                       (symlinkDest).c_str()), 0);
    const Json expSymlink = admin.request(std::string("playlist-export"), {
        {std::string("id"), plId},
        {std::string("path"), symlinkDest},
        {std::string("format"), std::string("csv")},
    });
    NT_VERIFY(!jBool(expSymlink, std::string("ok")));
    NT_COMPARE(jStr(expSymlink, std::string("code")), std::string("invalid-request"));
    NT_VERIFY(!nt::fileExists(realTarget));

    // 4. extension-catalogue-close refuses unknown/unowned route UUIDs and open enforces per-client cap.
    const Json closeUnknown = admin.request(std::string("extension-catalogue-close"), {
        {std::string("route_id"), nt::randomUuid()},
    });
    NT_VERIFY(!jBool(closeUnknown, std::string("ok")));
    NT_COMPARE(jStr(closeUnknown, std::string("code")), std::string("not-found"));

    // Determine admin's IPC connectionId via a quick artwork-sync call.
    const Json syncInit = admin.request(std::string("artwork-sync"), {
        {std::string("generation"), 1},
        {std::string("items"), Json::array()},
    });
    NT_VERIFY(jBool(syncInit, std::string("ok")));
    NT_COMPARE(ipc->m_artworkSyncClients.size(), std::size_t{1});
    const std::uint64_t adminConnId = ipc->m_artworkSyncClients.cbegin()->first;
    NT_VERIFY(adminConnId != 0);

    std::vector<std::string> syntheticRoutes;
    for (int i = 0; i < 64; ++i) {
        const std::string rid = nt::randomUuid();
        RuntimeIpcV2::CatalogueRouteState st;
        st.routeId = rid;
        st.clientId = adminConnId;
        st.extensionId = "synthetic.ext";
        st.destination = "home";
        ipc->m_catalogueRoutes.insert_or_assign(rid, std::move(st));
        syntheticRoutes.push_back(rid);
    }
    const Json openOverCap = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), std::string("synthetic.ext")},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(!jBool(openOverCap, std::string("ok")));
    NT_COMPARE(jStr(openOverCap, std::string("code")), std::string("limit-exceeded"));
    for (const auto &rid : syntheticRoutes) {
        ipc->m_catalogueRoutes.erase(rid);
    }

    // 5. artwork-ready backpressure retention: failed sendEventToClient retains readyQueue until drained.
    {
        auto &syncState = ipc->m_artworkSyncClients[adminConnId];
        RuntimeIpcV2::DesiredArtworkEntry entry;
        entry.item.key = "bp-art-key";
        entry.item.generation = 1;
        entry.item.source = "local";
        entry.completed = true;
        syncState.desired.insert_or_assign(entry.item.key, entry);

        const muzaiten::native::Json oversizedItem{
            {"key", "bp-art-key"},
            {"status", "ready"},
            {"path", std::string(1400, 'a')},
        };
        ipc->enqueueArtworkReadyItem(adminConnId, oversizedItem);
        ipc->m_artworkReadyCoalesceTimer.stop();

        const auto savedLimits = coreApp->m_ipc->limits();
        auto tightLimits = savedLimits;
        tightLimits.maxOutboundBytes = 1024;
        coreApp->m_ipc->setLimits(tightLimits);

        ipc->flushArtworkReadyQueues();
        NT_COMPARE(syncState.readyQueue.size(), 1);

        coreApp->m_ipc->setLimits(savedLimits);
        ipc->onClientOutboundDrained(adminConnId);
        NT_COMPARE(syncState.readyQueue.size(), 0);

        const auto received = admin.waitForEvent([](const Json &ev) {
            if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
            const auto items = jArr(ev, std::string("items"));
            return !items.empty() && jStr(asObj(items.at(0)), std::string("key")) == std::string("bp-art-key");
        }, 3000);
        NT_VERIFY(received);
    }

    // 6. DeferredRadioReply: refused/unavailable radio start does not poison dedup with "started".
    NT_VERIFY(jBool(admin.request(std::string("subscribe")), std::string("ok")));
    (void)admin.waitForEvent([](const Json &) { return false; }, 100);
    admin.clearEvents();

    const Json miss1 = admin.request(std::string("start-artist-radio"), {
        {std::string("artist"), std::string("No Such Artist Anywhere")},
        {std::string("command_id"), 9001},
    });
    NT_VERIFY2(jBool(miss1, std::string("ok")),
             std::string(jDump(miss1)).c_str());
    NT_COMPARE(jStr(miss1, std::string("radio")), std::string("unknown-artist"));
    NT_COMPARE(jBool(miss1, std::string("deduplicated"), true), false);

    const Json missReplay = admin.request(std::string("start-artist-radio"), {
        {std::string("artist"), std::string("No Such Artist Anywhere")},
        {std::string("command_id"), 9001},
    });
    NT_VERIFY(jBool(missReplay, std::string("ok")));
    NT_COMPARE(jStr(missReplay, std::string("radio")), std::string("unknown-artist"));
    NT_COMPARE(jBool(missReplay, std::string("deduplicated"), false), true);

    // Async deferred start: emits executed milestone only upon completion, not prematurely.
    admin.clearEvents();
    const Json startedRep = admin.request(std::string("start-artist-radio"), {
        {std::string("artist"), std::string("Artist Alpha")},
        {std::string("command_id"), 9002},
    });
    NT_VERIFY2(jBool(startedRep, std::string("ok")),
             std::string(jDump(startedRep)).c_str());
    NT_COMPARE(jStr(startedRep, std::string("radio")), std::string("started"));
    NT_COMPARE(jInt64(startedRep, std::string("command_id"), -1), 9002);

    const auto execMilestone = admin.waitForEvent([](const Json &ev) {
        return jStr(ev, std::string("type")) == std::string("milestone")
            && jStr(ev, std::string("stage")) == std::string("executed")
            && jInt64(ev, std::string("command_id"), -1) == 9002;
    }, 3000);
    NT_VERIFY(execMilestone);

    admin.close();
    diag.close();
    semantic.close();
    bool stopped = false;
    auto stopConn = runtime.stopped.connectScoped([&stopped](bool) { stopped = true; });
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(stopped, 10000);
}


void RuntimeIpcV2Test::playbackPriorityPausesBackgroundArtworkAndBackfillAndReservesCriticalArtSlots()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seedCore(/*publishSelection=*/true), "Failed to seed Core profile");
    NT_VERIFY(fx.corePath.has_value());
    fx.selectEndpoint();

    const std::string extId = std::string("org.example.playprio");
    const std::string manifestDir = joinPath(fx.stateRoot, std::string("data/extensions"));
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("playprio_helper.py"));
    const std::string logPath = joinPath(fx.tempDir.path(), std::string("playprio.log"));
    const std::string holdArtFlag = joinPath(fx.tempDir.path(), std::string("hold-art"));
    const std::string holdResolveFlag = joinPath(fx.tempDir.path(), std::string("hold-resolve"));
    const std::string jpgPath = joinPath(fx.tempDir.path(), std::string("cover.png"));
    NT_VERIFY(mkpath(manifestDir));

    NT_VERIFY(writeSolidPng(jpgPath, 256, 256, 80, 140, 210));

    const auto pyLit = [](const std::string &s) {
        return jsonStringInner(s);
    };
    const auto touch = [](const std::string &path) {
        LocalFile f(path);
        return f.open(OpenWriteOnly | OpenTruncate);
    };

    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/env python3
import hashlib, json, os, pathlib, sys, threading, time

LOG = pathlib.Path(%1)
JPG = pathlib.Path(%2)
HOLD_ART = pathlib.Path(%3)
HOLD_RESOLVE = pathlib.Path(%4)
LOCK = threading.Lock()
context = {}
pending = {}
next_id = 0
held_art = []
held_resolves = []
staged = {}

def send(kind, **fields):
    with LOCK:
        sys.stdout.write(json.dumps({"v": 1, "type": kind, **fields}) + "\n")
        sys.stdout.flush()

def reply(req_id, **result):
    send("reply", id=req_id, result=result)

def log_line(line):
    with LOCK:
        with LOG.open("a", encoding="utf-8") as fh:
            fh.write(line + "\n")

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def watcher():
    while True:
        time.sleep(0.01)
        if not HOLD_ART.exists():
            with LOCK:
                batch = list(held_art)
                held_art.clear()
            for req_id, res in batch:
                reply(req_id, **res)
        if not HOLD_RESOLVE.exists():
            with LOCK:
                batch = list(held_resolves)
                held_resolves.clear()
            for req_id, res in batch:
                reply(req_id, **res)

threading.Thread(target=watcher, daemon=True).start()

for raw in sys.stdin:
    if not raw.strip():
        continue
    msg = json.loads(raw)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "org.example.playprio", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-pp", "name": "PlayPrio Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "resource.fetch", "media.resolve"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            rows = []
            for i in range(12):
                rows.append({
                    "ref": {"service": "ppsvc", "item": "recording", "key": f"trk-{i}"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "artwork": {"ref": f"art-{i}"},
                    "fields": {"title": f"Track {i}", "duration_ms": 180000},
                    "listing": {"service": "ppsvc", "item": "recording", "key": f"trk-{i}",
                                "scope": "public", "playable": True},
                })
            reply(msg["id"], **context, items=rows, next=None, total_count=len(rows))
        elif method == "catalogue.detail":
            ref = (params.get("ref") or {}).get("key", "")
            log_line(f"detail:{ref}")
            item = {
                "ref": {"service": "ppsvc", "item": "recording", "key": ref},
                "subject_kind": "recording",
                "scope": "public",
                "artwork": {"ref": f"art-detail-{ref}"},
                "fields": {"title": f"Detail {ref}", "released": "2025-01-01", "duration_ms": 180000,
                           "credits": [{"role": "performer", "artist": {"name": "Backfill Artist"}}]},
                "listing": {"service": "ppsvc", "item": "recording", "key": ref,
                            "scope": "public", "playable": True},
            }
            reply(msg["id"], **context, item=item, items=[], next=None)
        elif method == "resource.fetch":
            ticket = params.get("ticket", "")
            ref = params.get("ref", "")
            log_line(f"fetch:{ref}")
            cache_dir = pathlib.Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
            rel = f"staged/{ticket}.png"
            full = cache_dir / rel
            full.parent.mkdir(parents=True, exist_ok=True)
            data = JPG.read_bytes()
            full.write_bytes(data)
            staged[ticket] = full
            actual_sha = hashlib.sha256(data).hexdigest()
            res = dict(context, ticket=ticket, path=rel, mime="image/png",
                       size=len(data), sha256=actual_sha)
            if HOLD_ART.exists():
                with LOCK:
                    held_art.append((msg["id"], res))
            else:
                reply(msg["id"], **res)
        elif method == "resource.consumed":
            ticket = params.get("ticket", "")
            p = staged.pop(ticket, None)
            if p is not None:
                p.unlink(missing_ok=True)
            reply(msg["id"], **context, ticket=ticket, released=True)
        elif method == "media.resolve":
            item = params.get("item", "")
            purpose = params.get("purpose", "")
            log_line(f"resolve:{purpose}:{item}")
            res = dict(context, handle={"url": "https://example.invalid/stream/" + item,
                                        "expires_at_ms": 4102444800000,
                                        "report_context": {"id": item}})
            if HOLD_RESOLVE.exists():
                with LOCK:
                    held_resolves.append((msg["id"], res))
            else:
                reply(msg["id"], **res)
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unknown_method"))
)PY"); script = fmtArg4(script, pyLit(logPath), pyLit(jpgPath), pyLit(holdArtFlag), pyLit(holdResolveFlag));
        const std::string bytes = script;
        NT_COMPARE(py.write(bytes), bytes.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }

    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Fixture Playback Priority")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("resource.fetch"), std::string("media.resolve")})},
            {std::string("services"), Json::array({std::string("ppsvc")})},
            {std::string("service_items"), Json::object({
                {std::string("recording"), Json::object({
                    {std::string("service"), std::string("ppsvc")},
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

    const auto parsedGen = muzaiten::domain::GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    auto *app = runtime.inlineRuntime();
    NT_VERIFY(app != nullptr && app->extensionHost() != nullptr && app->m_runtimeIpcV2 != nullptr);

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("playprio-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("artwork")})},
    }), std::string("ok")));

    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), extId}}), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("extensions-connect"), {{std::string("id"), extId}}), std::string("ok")));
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
    NT_COMPARE(items.size(), 12);

    const auto readLog = [&logPath]() {
        LocalFile f(logPath);
        return f.open(OpenReadOnly) ? f.readAll() : std::string{};
    };
    const auto makeSyncItem = [&](int i, const std::string &key, const std::string &prio) {
        return Json::object({
            {std::string("key"), key}, {std::string("source"), std::string("extension")}, {std::string("route_id"), routeId},
            {std::string("artwork_handle"), asObj(asObj(items.at(i))[std::string("artwork")])[std::string("handle")]},
            {std::string("tier"), 256}, {std::string("generation"), 1}, {std::string("priority"), prio},
        });
    };

    // Part 1: Viewport catalogue rows leave reservedPrioritySlots (2) open for Critical artwork.
    NT_VERIFY(touch(holdArtFlag));
    Json viewportBatch = Json::array();
    for (int i = 0; i < 6; ++i) viewportBatch.push_back(makeSyncItem(i, ("vp-" + std::to_string(i)), std::string("viewport")));
    const Json vpRep = admin.request(std::string("artwork-sync"), {{std::string("items"), viewportBatch}, {std::string("idle_ms"), 100}});
    NT_COMPARE(jInt(vpRep, std::string("pending")), 6);
    NT_TRY_COMPARE_WITH_TIMEOUT(countSubstr(readLog(), "fetch:"), 4, 5000);
    NT_WAIT(80);
    NT_COMPARE(countSubstr(readLog(), "fetch:"), 4);
    NT_COMPARE(app->m_runtimeIpcV2->m_activeCatalogueArtwork.size(), std::size_t{4});

    // Adding 2 Critical items immediately uses the 2 reserved slots even while 4 Viewport items are held.
    viewportBatch.push_back(makeSyncItem(6, std::string("crit-6"), std::string("critical")));
    viewportBatch.push_back(makeSyncItem(7, std::string("crit-7"), std::string("critical")));
    const Json critRep = admin.request(std::string("artwork-sync"), {{std::string("items"), viewportBatch}, {std::string("idle_ms"), 100}});
    NT_VERIFY(jBool(critRep, std::string("ok")));
    NT_TRY_COMPARE_WITH_TIMEOUT(countSubstr(readLog(), "fetch:"), 6, 5000);
    NT_VERIFY(readLog().contains("fetch:art-6\n"));
    NT_VERIFY(readLog().contains("fetch:art-7\n"));
    NT_COMPARE(app->m_runtimeIpcV2->m_activeCatalogueArtwork.size(), std::size_t{6});

    // Release Part 1 artwork and clear sync demand.
    NT_VERIFY(removeFile(holdArtFlag));
    NT_TRY_VERIFY_WITH_TIMEOUT(app->m_runtimeIpcV2->m_activeCatalogueArtwork.empty()
                             && app->m_runtimeIpcV2->m_queuedCatalogueArtwork.empty(), 5000);
    NT_VERIFY(jBool(admin.request(std::string("artwork-sync"), {{std::string("items"), Json::array()}}), std::string("ok")));

    // Part 2: Active foreground media.resolve pauses background viewport artwork, raw track
    // artwork bytes, and queue metadata backfill, then resumes them immediately on completion.
    std::vector<std::pair<std::string, bool>> signalEvents;
    auto fgConn = app->extensionHost()->foregroundMediaResolveChanged.connectScoped(
        [&](const std::string &id, bool active) { signalEvents.emplace_back(id, active); });

    NT_VERIFY(touch(holdResolveFlag));
    Track playTrack;
    playTrack.path = MediaRef{extId, "trk-0"}.toUri();
    playTrack.queueOccurrenceId = "occ-play-0";
    playTrack.extensionConnectionId = connId;
    playTrack.title = "Play Track";

    bool resolveCompleted = false;
    bool resolveOk = false;
    app->extensionHost()->resolver().resolve(
        playTrack, ResolvePurpose::Play, QualityPolicy{},
        [&](Async::Result<PlayableSource> res) {
            resolveCompleted = true;
            resolveOk = res.ok();
        });
    NT_VERIFY(app->extensionHost()->hasForegroundMediaResolve(extId));
    NT_TRY_VERIFY_WITH_TIMEOUT(readLog().contains("resolve:play:trk-0\n"), 5000);

    // Queue a backfill-needing track (missing date/artist/art), a viewport artwork-sync item,
    // and a background ExtensionHost::requestTrackArtworkBytes item while media.resolve is held.
    Track backfillTrack;
    backfillTrack.path = MediaRef{extId, "trk-backfill"}.toUri();
    backfillTrack.queueOccurrenceId = "occ-bf-1";
    backfillTrack.extensionConnectionId = connId;
    backfillTrack.title = "Needs Backfill";
    app->m_player->resetQueue({backfillTrack});
    app->pumpExtensionQueueBackfill();

    Json pausedViewport = Json::array();
    pausedViewport.push_back(makeSyncItem(8, std::string("paused-vp-8"), std::string("viewport")));
    NT_VERIFY(jBool(admin.request(std::string("artwork-sync"), {{std::string("items"), pausedViewport}, {std::string("idle_ms"), 100}}), std::string("ok")));

    bool rawArtDone = false;
    bool rawArtOk = false;
    app->extensionHost()->requestTrackArtworkBytes(
        extId, connId, "art-bg-raw",
        [&](ExtensionArtwork::VerifiedBytes bytes, std::string err) {
            rawArtDone = true;
            rawArtOk = err.empty() && !bytes.encoded.empty();
        }, {}, 256, /*highPriority=*/false);

    NT_WAIT(120);
    NT_COMPARE(resolveCompleted, false);
    NT_COMPARE(rawArtDone, false);
    const std::string logWhileHeld = readLog();
    NT_VERIFY(!logWhileHeld.contains("fetch:art-8\n"));
    NT_VERIFY(!logWhileHeld.contains("fetch:art-bg-raw\n"));
    NT_VERIFY(!logWhileHeld.contains("detail:trk-backfill\n"));

    // Release foreground media.resolve -> all paused work resumes immediately and completes.
    NT_VERIFY(removeFile(holdResolveFlag));
    NT_TRY_VERIFY_WITH_TIMEOUT(resolveCompleted, 5000);
    NT_VERIFY(resolveOk);
    NT_VERIFY(!app->extensionHost()->hasForegroundMediaResolve(extId));
    NT_TRY_VERIFY_WITH_TIMEOUT(readLog().contains("fetch:art-8\n"), 5000);
    NT_TRY_VERIFY_WITH_TIMEOUT(readLog().contains("fetch:art-bg-raw\n"), 5000);
    NT_TRY_VERIFY_WITH_TIMEOUT(readLog().contains("detail:trk-backfill\n"), 5000);
    NT_TRY_VERIFY_WITH_TIMEOUT(rawArtDone && rawArtOk, 5000);
    NT_VERIFY(signalEvents.size() >= 2);
    NT_COMPARE(signalEvents.front().first, extId);
    NT_COMPARE(signalEvents.front().second, true);
    NT_COMPARE(signalEvents.back().first, extId);
    NT_COMPARE(signalEvents.back().second, false);

    admin.close();
    bool stopped = false;
    auto stopConn = runtime.stopped.connectScoped([&stopped](bool) { stopped = true; });
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(stopped, 10000);
}

#include "test_extension_leases_reporting_common.h"

using namespace ext_leases_test;

void ExtensionLeasesReportingTest::connectionlessBarePlaybackCreatesFlaggableCoreRecording()
{
    HostFixture fx;
    const nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", fx.rootPath());
    const auto stores = StoreGeneration::select();
    fx.paths = ExtensionHost::defaultPaths(stores.profile());
    { std::error_code mkEc_; fs::create_directories(fx.paths.manifestDirs.front(), mkEc_); NT_VERIFY(!mkEc_); }

    const auto patchMetadataTitle = [&](const std::string &extId, const std::string &title) {
        const std::string scriptPath = fx.filePath("bin/" + extId + ".py");
        auto content = nt::readFile(scriptPath);
        if (!content) return false;
        const std::string anchor = "\"source_attribution\": \"Synthetic Provider Label\",\n";
        const std::string replacement = anchor + "            \"metadata\": {\"title\": \"" + title + "\"},\n";
        const std::size_t pos = content->find(anchor);
        if (pos == std::string::npos) return false;
        content->replace(pos, anchor.size(), replacement);
        return nt::writeFile(scriptPath, *content);
    };
    const auto addYtmManifestFields = [&](const std::string &extId) {
        const fs::path mfPath = fs::path(fx.paths.manifestDirs.front()) / (extId + ".extension.json");
        auto raw = nt::readFile(mfPath);
        if (!raw) return false;
        auto parsed = nj::parseJsonObject(*raw);
        if (!parsed) return false;
        auto manifest = std::move(*parsed);
        manifest["services"] = nj::Json::array({"youtube-music", "youtube"});
        manifest["service_items"] = nj::Json{{"recording", nj::Json{
            {"service", "youtube"}, {"item", "video"}, {"playable", true}}}};
        return nt::writeFile(mfPath, nj::dumpJson(manifest));
    };

    const std::string connlessId = "example.connectionless";
    const std::string connectedId = "example.connected";
    const std::string signedOutId = "example.signedout";
    const std::string connlessItem = "Abc_def-123";
    const std::string connectedItem = "ConnVid_001";
    NT_VERIFY(fx.addE1b(connlessId, {}, {"actions", "media.resolve"}, {}));
    NT_VERIFY(patchMetadataTitle(connlessId, "Connectionless synthetic track"));
    NT_VERIFY(addYtmManifestFields(connlessId));

    NT_VERIFY(fx.addE1b(connectedId, {}, {"actions", "connections", "media.resolve"}, {}, "acct-conn"));
    NT_VERIFY(patchMetadataTitle(connectedId, "Connected synthetic track"));
    NT_VERIFY(addYtmManifestFields(connectedId));

    NT_VERIFY(fx.addE1b(signedOutId, {}, {"actions", "connections", "media.resolve"}, {}, "acct-out"));
    NT_VERIFY(patchMetadataTitle(signedOutId, "Signed-out synthetic track"));
    NT_VERIFY(addYtmManifestFields(signedOutId));

    const auto generation = GenerationId::mint();
    const auto history = HistoryPath::checked(stores.profile(), generation);
    NT_VERIFY(history);
    {
        std::optional<CoreResult<void>> ready;
        DomainCoordinator seed(*history, DomainOpen::InitializePair, [&](auto result) { ready = std::move(result); });
        NT_TRY_VERIFY(ready && *ready);
        bool closed = false;
        seed.close([&] { closed = true; });
        NT_TRY_VERIFY(closed);
    }

    RuntimeHost runtime(RuntimeHost::Mode::Inline, [] { return new FakeBackend; });
    nt::SignalSpy stopped(runtime.stopped);
    runtime.start(stores, generation);
    NT_TRY_VERIFY(runtime.isReady());
    auto *app = runtime.inlineRuntime();
    auto *host = app->extensionHost();
    NT_TRY_VERIFY(nj::getBool(
        host->handleIpc("extensions-status", muzaiten::native::Json::object()), "storage_ready"));

    NT_VERIFY2(host->setEnabled(connlessId, true), host->lastError().c_str());
    NT_VERIFY2(host->setEnabled(connectedId, true), host->lastError().c_str());
    NT_VERIFY2(host->setEnabled(signedOutId, true), host->lastError().c_str());
    NT_VERIFY(nj::getBool(
        host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", connectedId}}), "ok"));
    std::string connectedAccount;
    NT_TRY_VERIFY(!(connectedAccount = host->activeConnectionId(connectedId)).empty());

    const auto declared = host->serviceRouting()->extension(connlessId);
    NT_VERIFY(declared.has_value());
    NT_VERIFY(!declared->usesConnections);
    NT_COMPARE(declared->primaryService(), std::string("youtube-music"));
    NT_VERIFY(declared->playableServiceItem().has_value());
    NT_VERIFY(host->activeConnectionId(connlessId).empty());

    const auto file = selectedDatabase(stores.profile(), generation, "core.sqlite");
    const auto queryId = [&](const std::string &ext, const std::string &acct, const std::string &svc,
                             const std::string &itemKind, const std::string &key, const std::string &recKind) {
        return outboxQuery(file, R"(SELECT COALESCE((SELECT public_id FROM ops_observation_identity
            WHERE scope = 1 AND extension = ? AND account = ? AND service = ? AND item = ?
              AND opaque_key = ? AND record_kind = ?), ''))",
            {ext, acct, svc, itemKind, key, recKind}).toString();
    };

    // Part 1: Connectionless bare playback commits under scope=1, account='@extension' with private-metadata/1,
    // accepted listing-of, zero identified-by, durable recording, and durable never_radio flag.
    Track connlessTrack;
    connlessTrack.path = MediaRef{connlessId, connlessItem}.toUri();
    NT_VERIFY(connlessTrack.extensionConnectionId.empty());
    NT_VERIFY(connlessTrack.extensionListingId.empty());
    NT_VERIFY(!connlessTrack.extensionListing.has_value());
    NT_VERIFY(!connlessTrack.localCatalogue.has_value());

    app->player()->resetQueue({connlessTrack});
    app->player()->playAt(0);
    NT_TRY_COMPARE(app->backend()->state(), PlaybackBackend::State::Playing);
    NT_COMPARE(app->player()->currentTrack().title, "Connectionless synthetic track");
    NT_VERIFY(app->player()->activeSource().connectionId.empty());
    NT_VERIFY(app->player()->activeSource().listingId.empty());

    std::string recId;
    std::string lstId;
    NT_TRY_VERIFY((recId = queryId(connlessId, "@extension", "youtube", "video", connlessItem, "recording"))
                    .starts_with("recording_"));
    NT_TRY_VERIFY((lstId = queryId(connlessId, "@extension", "youtube-music", "video", connlessItem, "listing"))
                    .starts_with("listing_"));
    NT_COMPARE(outboxQuery(file, "SELECT count(*) FROM ops_observation_identity WHERE account = 'media'").toInt(), 0);
    NT_COMPARE(outboxQuery(file, "SELECT count(*) FROM ops_observation_identity WHERE scope = 0").toInt(), 0);

    {
        const auto held = CoreStore::open(history->corePath());
        NT_VERIFY(held);
        const auto recRow = held->find(recId);
        NT_VERIFY(recRow && *recRow);
        NT_COMPARE((*recRow)->kind, "recording");

        const auto lstRow = held->find(lstId);
        NT_VERIFY(lstRow && *lstRow);
        const auto lstBody = decodeRecord((*lstRow)->body);
        NT_COMPARE(std::string(textMember(lstBody, "scope")), "account");
        NT_COMPARE(std::string(textMember(lstBody, "service")), "youtube-music");
        NT_COMPARE(std::string(textMember(lstBody, "key")), connlessItem);
        NT_COMPARE(std::string(textMember(lstBody, "instance")),
                 connlessId + "/@extension/video/recording");

        const auto resolved = held->recordingForHeldListing(lstId);
        NT_VERIFY(resolved && resolved->has_value());
        NT_COMPARE(**resolved, recId);

        const auto linkHead = held->linkHeads({lstId, "listing-of", EntityTarget{recId}});
        NT_VERIFY(linkHead.has_value());
        NT_COMPARE(linkHead->state, LinkState::Accepted);

        const auto evCount = outboxQuery(file,
            "SELECT count(*) FROM record WHERE kind = 'evidence'").toInt();
        NT_VERIFY(evCount >= 1);
        const auto idByCount = outboxQuery(file,
            "SELECT count(*) FROM link_key WHERE relation = 'identified-by'").toInt();
        NT_COMPARE(idByCount, 0);
    }

    std::vector<std::string> changed;
    NT_VERIFY(app->setTrackFlagForSong(connlessTrack.path, "never_radio", true, &changed));
    NT_COMPARE(changed, std::vector<std::string>{connlessTrack.path});

    // Part 2 (Connected-extension control): A connected extension's bare playback lands on its active connection ID
    // and never on @extension; a signed-out connection-capable extension refuses admission instead of using @extension.
    Track connTrack;
    connTrack.path = MediaRef{connectedId, connectedItem}.toUri();
    app->player()->resetQueue({connTrack});
    app->player()->playAt(0);
    NT_TRY_COMPARE(app->backend()->state(), PlaybackBackend::State::Playing);
    NT_COMPARE(app->player()->currentTrack().title, "Connected synthetic track");
    NT_TRY_VERIFY(queryId(connectedId, connectedAccount, "youtube", "video", connectedItem, "recording")
                    .starts_with("recording_"));
    NT_TRY_VERIFY(queryId(connectedId, connectedAccount, "youtube-music", "video", connectedItem, "listing")
                    .starts_with("listing_"));
    NT_COMPARE(outboxQuery(file,
        "SELECT count(*) FROM ops_observation_identity WHERE extension = ? AND account = '@extension'",
        {connectedId}).toInt(), 0);

    Track signedOutTrack;
    signedOutTrack.path = MediaRef{signedOutId, "OutVid_0001"}.toUri();
    signedOutTrack.title = "Signed-out synthetic track";
    const auto refused = host->prepareExtensionTrackObservation(signedOutTrack);
    NT_VERIFY(!refused.has_value());
    NT_COMPARE(outboxQuery(file,
        "SELECT count(*) FROM ops_observation_identity WHERE extension = ? AND account = '@extension'",
        {signedOutId}).toInt(), 0);

    runtime.shutdown();
    NT_TRY_COMPARE(stopped.size(), 1);
    NT_VERIFY(stopped.arg<0>(0));
}

// Exercises two helper processes, an account rotation, and 30+ Core read, enqueue,
// and link-proposal round trips without fixed sleeps (~2 s total).
void ExtensionLeasesReportingTest::listingOwnershipEnforcesPublicManifestAndAccountScope()
{
    const std::string ownerId = "example.owner";
    const std::string otherId = "example.other";
    HostFixture fx;
    NT_VERIFY(fx.dir.isValid());
    NT_VERIFY(fx.addE1b(ownerId, {}, {"actions", "media.resolve"},
                      {"connections", "library.read", "library.command"}, "acct-A"));
    NT_VERIFY(fx.addE1b(otherId, {}, {"actions", "media.resolve"},
                      {"connections", "library.read", "library.command"}, "acct-other"));
    const auto setServices = [&](const std::string &extId, const nj::Json &services) {
        const fs::path mfPath = fs::path(fx.paths.manifestDirs.front()) / (extId + ".extension.json");
        auto raw = nt::readFile(mfPath);
        if (!raw) return false;
        auto parsed = nj::parseJsonObject(*raw);
        if (!parsed) return false;
        (*parsed)["services"] = services;
        return nt::writeFile(mfPath, nj::dumpJson(*parsed));
    };
    NT_VERIFY(setServices(ownerId, nj::Json::array({"youtube-music"})));
    NT_VERIFY(setServices(otherId, nj::Json::array({"qobuz"})));
    NT_VERIFY(fx.start());

    auto profile = AppPaths::Profile{};
    profile.root = canonicalOrString(fx.rootPath());
    profile.data = fx.filePath("core-data");
    profile.state = fx.filePath("core-state");
    profile.cache = fx.filePath("core-cache");
    profile.config = fx.filePath("core-config");
    for (const auto &d : {profile.data, profile.state, profile.cache, profile.config}) {
        const std::string qd = d;
        { std::error_code mkEc_; fs::create_directories(qd, mkEc_); NT_VERIFY(!mkEc_); }
        NT_VERIFY(::chmod(qd.c_str(), 0700) == 0);
    }
    const auto gen = GenerationId::mint();
    const auto corePath = CorePath::checked(profile, gen);
    const auto histPath = HistoryPath::checked(profile, gen);
    NT_VERIFY(corePath && histPath);

    std::optional<CoreResult<void>> ready;
    DomainCoordinator coordinator(*histPath, DomainOpen::InitializePair, [&](auto r) { ready = std::move(r); });
    NT_TRY_VERIFY(ready && *ready);
    fx.host->bindCatalogueOwner(coordinator);

    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    Database library("ownership-library");
    PlaylistDatabase playlists("ownership-playlists");
    QueueSession session(player, library, playlists, *fx.settings, false);
    session.bindCore(coordinator);
    session.loadQueueState();
    fx.host->setQueueBridge({
        .currentQueue = [&] { return player.queue(); },
        .beginEnqueue = [&](bool playNext) { return session.beginExtensionEnqueue(playNext); },
    });

    NT_VERIFY(fx.enableAndConnect(ownerId, {"connections", "library.read", "library.command"}));
    NT_VERIFY(fx.enableAndConnect(otherId, {"connections", "library.read", "library.command"}));
    const auto connAOpt = fx.activeConnection(ownerId);
    const auto connOtherOpt = fx.activeConnection(otherId);
    NT_VERIFY(connAOpt && connOtherOpt);
    const std::string connA = connAOpt->ref.id;

    const std::string recPubYtm = TypeId::mint("recording").format();
    const std::string lstPubYtm = TypeId::mint("listing").format();
    const std::string recPubQobuz = TypeId::mint("recording").format();
    const std::string lstPubQobuz = TypeId::mint("listing").format();
    const std::string recAcctA = TypeId::mint("recording").format();
    const std::string lstAcctA = TypeId::mint("listing").format();
    const std::string recBadInst = TypeId::mint("recording").format();
    const std::string lstBadInst = TypeId::mint("listing").format();
    const std::string recExtOwned = TypeId::mint("recording").format();
    const std::string lstExtOwned = TypeId::mint("listing").format();
    const std::string recTarget = TypeId::mint("recording").format();

    const auto submitSync = [&](muzaiten::domain::CoreCommand cmd) -> CoreResult<CoreCommandOutcome> {
        std::optional<CoreResult<CoreCommandOutcome>> out;
        auto req = coordinator.submit(coordinator.aliveToken(), std::move(cmd), [&](auto r) { out = std::move(r); });
        if (!req) return std::unexpected(req.error());
        if (!nt::waitFor([&] { return out.has_value(); }, 5000))
            return std::unexpected(CoreError{CoreErrorCode::Cancelled, "timeout"});
        return *out;
    };

    {
        auto coreSnap = CoreStore::open(*corePath);
        NT_VERIFY(coreSnap);
        const auto install = coreSnap->installation();
        NT_VERIFY(install);
        const auto nowMs = static_cast<std::uint64_t>(currentEpochMs());
        auto makeAnchor = [](std::string_view eid) {
            auto m = object();
            setMember(m, "id", stringValue(eid));
            return encodeRecord(m);
        };
        auto makePublicListing = [](std::string_view lid, std::string_view service, std::string_view key) {
            auto m = object();
            setMember(m, "id", stringValue(lid));
            setMember(m, "scope", stringValue("public"));
            setMember(m, "service", stringValue(service));
            setMember(m, "key", stringValue(key));
            return encodeRecord(m);
        };
        auto makeAccountListing = [](std::string_view lid, std::string_view service,
                                     std::string_view key, std::string_view instance) {
            auto m = object();
            setMember(m, "id", stringValue(lid));
            setMember(m, "scope", stringValue("account"));
            setMember(m, "service", stringValue(service));
            setMember(m, "key", stringValue(key));
            setMember(m, "instance", stringValue(instance));
            return encodeRecord(m);
        };
        auto makeLink = [&](std::string_view from, std::string_view to) {
            auto m = object();
            setMember(m, "id", stringValue(TypeId::mint("link").format()));
            setMember(m, "origin", stringValue(install->writerOrigin));
            setMember(m, "from", stringValue(from));
            setMember(m, "relation", stringValue("listing-of"));
            setMember(m, "to", stringValue(to));
            setMember(m, "state", stringValue("accepted"));
            setMember(m, "at", Value{nowMs});
            setMember(m, "supersedes", Value{Value::Array{}});
            return encodeRecord(m);
        };

        AdmitCatalogue batch;
        batch.origin = install->writerOrigin;
        for (const auto &r : {recPubYtm, recPubQobuz, recAcctA, recBadInst, recExtOwned, recTarget})
            batch.records.push_back({RecordKind::Recording, makeAnchor(r)});
        batch.records.push_back({RecordKind::Listing, makePublicListing(lstPubYtm, "youtube-music", "ytm-pub-1")});
        batch.records.push_back({RecordKind::Listing, makePublicListing(lstPubQobuz, "qobuz", "qobuz-pub-1")});
        batch.records.push_back({RecordKind::Listing, makeAccountListing(
            lstAcctA, "youtube-music", "acct-a-1", ownerId + "/" + connA + "/video/recording")});
        batch.records.push_back({RecordKind::Listing, makeAccountListing(
            lstBadInst, "youtube-music", "bad-inst-1", ownerId + "/wrong-conn/video/recording")});
        batch.records.push_back({RecordKind::Listing, makeAccountListing(
            lstExtOwned, "youtube-music", "ext-own-1", ownerId + "/@extension/video/recording")});
        batch.records.push_back({RecordKind::Link, makeLink(lstPubYtm, recPubYtm)});
        batch.records.push_back({RecordKind::Link, makeLink(lstPubQobuz, recPubQobuz)});
        batch.records.push_back({RecordKind::Link, makeLink(lstAcctA, recAcctA)});
        batch.records.push_back({RecordKind::Link, makeLink(lstBadInst, recBadInst)});
        batch.records.push_back({RecordKind::Link, makeLink(lstExtOwned, recExtOwned)});
        const auto seeded = submitSync({TypeId::mint("ext").format(), std::move(batch), {}});
        NT_VERIFY2(seeded.has_value(), seeded ? "" : seeded.error().detail.c_str());

        for (const auto &[rec, score] : std::array<std::pair<std::string, unsigned>, 4>{{
                 {recPubYtm, 85U}, {recPubQobuz, 75U}, {recAcctA, 90U}, {recExtOwned, 70U}}}) {
            const auto rated = submitSync({TypeId::mint("edit").format(),
                EditAnnotation{install->listener, rec, static_cast<std::int64_t>(nowMs), RatingEdit{score}}, {}});
            NT_VERIFY(rated.has_value());
        }
    }

    // Seed v30 account observation ownership rows for lstAcctA, lstBadInst, and lstExtOwned.
    {
        bool flushed = false;
        coordinator.flush(coordinator.aliveToken(), [&](bool) { flushed = true; });
        NT_TRY_VERIFY(flushed);
        const auto dbFile = corePath->filePath();
        const auto insertObs = [&](const std::string &acct, const std::string &key, const std::string &lid) {
            return outboxQuery(dbFile,
                "INSERT INTO ops_observation_identity(scope,extension,account,service,item,opaque_key,record_kind,public_id) "
                "VALUES(1, ?, ?, 'youtube-music', 'video', ?, 'listing', ?)",
                {ownerId, acct, key, lid}).isValid();
        };
        NT_VERIFY(insertObs(connA, "acct-a-1", lstAcctA));
        NT_VERIFY(insertObs(connA, "bad-inst-1", lstBadInst));
        NT_VERIFY(insertObs("@extension", "ext-own-1", lstExtOwned));
    }

    // An accepted enqueue changes the live queue, and the queue session saves
    // it to Core after a debounce, advancing the frontier. Saving it first
    // keeps that write from landing between this read and the command.
    auto currentFrontier = [&]() -> std::int64_t {
        std::optional<bool> saved;
        session.flushCoreQueue([&](bool ok) { saved = ok; });
        if (!nt::waitFor([&] { return saved.has_value(); }, 5000) || !*saved) return -1;
        const auto snap = CoreStore::open(*corePath);
        if (!snap) return -1;
        const auto inst = snap->installation();
        return inst ? static_cast<std::int64_t>(inst->frontier) : -1;
    };
    int opSeq = 0;
    const auto errorCode = [](const nj::Json &reply) {
        return nj::getString(nj::getObjectOrEmpty(reply, "error"), "code");
    };
    const auto checkRead = [&](const std::string &ext, const std::string &listing, bool expectAllowed, int expectedScore = 0) {
        const auto src = fx.callAction(ext, "lib-read", {
            {"query", "sources"}, {"listings", nj::Json::array({listing})},
        });
        const auto pers = fx.callAction(ext, "lib-read", {
            {"query", "personal"}, {"listings", nj::Json::array({listing})},
        });
        if (expectAllowed) {
            NT_VERIFY2(src.contains("result"), nj::dumpJson(src).c_str());
            NT_VERIFY2(pers.contains("result"), nj::dumpJson(pers).c_str());
            const auto items = nj::getArrayOrEmpty(nj::getObjectOrEmpty(pers, "result"), "items");
            NT_COMPARE(items.size(), 1);
            NT_COMPARE(nj::getInt(nj::getObjectOrEmpty(items.front(), "rating"), "score"), expectedScore);
        } else {
            NT_COMPARE(errorCode(src), "scope_denied");
            NT_COMPARE(errorCode(pers), "scope_denied");
        }
    };
    const auto checkEnqueue = [&](const std::string &ext, const std::string &listing, bool expectAllowed) {
        const auto rev = currentFrontier();
        NT_VERIFY(rev >= 0);
        const auto reply = fx.callAction(ext, "lib-command", {
            {"operation_id", "op-enq-" + std::to_string(++opSeq)},
            {"command", "enqueue"},
            {"expected_revision", rev},
            {"args", nj::Json{{"items", nj::Json::array({nj::Json{
                {"item", "item-" + std::to_string(opSeq)},
                {"listing", listing},
                {"title", "Owned Check"},
            }})}}},
        });
        if (expectAllowed) {
            NT_VERIFY2(reply.contains("result"), nj::dumpJson(reply).c_str());
        } else {
            NT_COMPARE(errorCode(reply), "scope_denied");
        }
    };
    const auto checkProposeLink = [&](const std::string &ext, const std::string &listing, bool expectAllowed) {
        const auto rev = currentFrontier();
        NT_VERIFY(rev >= 0);
        const auto reply = fx.callAction(ext, "lib-command", {
            {"operation_id", "op-link-" + std::to_string(++opSeq)},
            {"command", "propose-link"},
            {"expected_revision", rev},
            {"args", nj::Json{
                {"listing", listing},
                {"recording", recTarget},
                {"evidence", nj::Json{{"isrc", "GBARL9300135"}, {"confidence", 90}}},
            }},
        });
        if (expectAllowed) {
            NT_VERIFY2(reply.contains("result"), nj::dumpJson(reply).c_str());
        } else {
            NT_COMPARE(errorCode(reply), "scope_denied");
        }
    };

    // 1. example.owner under connA:
    //    - public youtube-music (declared): allowed across read, enqueue, propose-link
    //    - public qobuz (undeclared): scope_denied across all three
    //    - account lstAcctA (exact owner + consistent instance): allowed across all three
    //    - account lstBadInst (inconsistent instance): scope_denied across all three
    //    - @extension lstExtOwned (same extension): allowed across all three
    checkRead(ownerId, lstPubYtm, true, 85);
    checkEnqueue(ownerId, lstPubYtm, true);
    checkProposeLink(ownerId, lstPubYtm, true);

    checkRead(ownerId, lstPubQobuz, false);
    checkEnqueue(ownerId, lstPubQobuz, false);
    checkProposeLink(ownerId, lstPubQobuz, false);

    checkRead(ownerId, lstAcctA, true, 90);
    checkEnqueue(ownerId, lstAcctA, true);
    checkProposeLink(ownerId, lstAcctA, true);

    checkRead(ownerId, lstBadInst, false);
    checkEnqueue(ownerId, lstBadInst, false);
    checkProposeLink(ownerId, lstBadInst, false);

    checkRead(ownerId, lstExtOwned, true, 70);
    checkEnqueue(ownerId, lstExtOwned, true);
    checkProposeLink(ownerId, lstExtOwned, true);

    // 2. example.other (declares only qobuz):
    //    - public qobuz: allowed across all three
    //    - public youtube-music: scope_denied across all three
    //    - example.owner's @extension listing: scope_denied across all three
    checkRead(otherId, lstPubQobuz, true, 75);
    checkEnqueue(otherId, lstPubQobuz, true);
    checkProposeLink(otherId, lstPubQobuz, true);

    checkRead(otherId, lstPubYtm, false);
    checkEnqueue(otherId, lstPubYtm, false);
    checkProposeLink(otherId, lstPubYtm, false);

    checkRead(otherId, lstExtOwned, false);
    checkEnqueue(otherId, lstExtOwned, false);
    checkProposeLink(otherId, lstExtOwned, false);

    // 3. Account-switch control: switch example.owner from acct-A (connA) to acct-B (connB).
    //    Declared public youtube-music remains authorized across all three surfaces, while
    //    Account A's private listing becomes scope_denied across all three.
    fx.callAction(ownerId, "switch-account", {{"account", "acct-B"}});
    NT_TRY_VERIFY(fx.activeConnection(ownerId) && fx.activeConnection(ownerId)->ref.id != connA);

    checkRead(ownerId, lstPubYtm, true, 85);
    checkEnqueue(ownerId, lstPubYtm, true);
    checkProposeLink(ownerId, lstPubYtm, true);

    checkRead(ownerId, lstAcctA, false);
    checkEnqueue(ownerId, lstAcctA, false);
    checkProposeLink(ownerId, lstAcctA, false);

    bool closed = false;
    coordinator.close([&] { closed = true; });
    NT_TRY_VERIFY(closed);
    NT_VERIFY(fx.close());
}

void ExtensionLeasesReportingTest::outboxDurabilityLocalFailureStopsAdmissionUpstreamOutageContinues()
{
    // Part A: Failed local outbox storage MUST stop admission of new reportable playback.
    {
        HostFixture badStore;
        NT_VERIFY(badStore.dir.isValid());
        NT_VERIFY(badStore.addE1b("example.storefail"));
        NT_VERIFY(badStore.start());
        NT_VERIFY(badStore.host->setEnabled("example.storefail", true));
        NT_VERIFY(badStore.close());

        // The approved provider restarts with a path that cannot hold the outbox.
        badStore.paths.outboxPath = badStore.filePath("unavailable.sqlite");
        { std::error_code mkEc_; fs::create_directories(badStore.paths.outboxPath, mkEc_); NT_VERIFY(!mkEc_); }
        NT_VERIFY(badStore.start(/*expectStorageReady=*/false));
        NT_TRY_COMPARE(badStore.host->serviceRouting()->connectionStorage(),
                     ServiceRoutingTable::ConnectionStorage::Unavailable);
        NT_VERIFY(!badStore.host->isStorageHealthy());
        std::string err;
        NT_VERIFY(!badStore.host->canAdmitReportablePlayback("example.storefail", &err));
        NT_VERIFY(!err.empty());

        auto *backend = new FakeBackend();
        PlayerCore player(backend);
        player.setMediaResolver(&badStore.host->resolver());
        nt::SignalSpy skipped(player.trackStartSkipped);
        player.resetQueue({makeExtTrack("example.storefail", "item-1")});
        player.playAt(0);
        NT_VERIFY(nt::waitFor([&] { return skipped.count() == 1; }, 5000));
        NT_COMPARE(backend->state(), PlaybackBackend::State::Stopped);
        NT_VERIFY(backend->playUrls.empty());
    }

    // Part B: Upstream outage / helper crash NEVER stops active playback; outbox preserves rows;
    //         output switch keeps logical session; gapless transition suppresses spurious seek;
    //         listen correlation attaches listen_id cleanly.
    const std::string id = "example.outage";
    HostFixture fx;
    NT_VERIFY(fx.dir.isValid());
    NT_VERIFY(fx.addE1b(id, "no-ack"));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));

    std::vector<PlaybackSessionEvent> capturedEvents;
    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([&](const PlaybackSessionEvent &ev) {
        capturedEvents.push_back(ev);
        fx.host->recordSessionEvent(ev);
    });

    player.resetQueue({
        makeExtTrack(id, "item-1", "Song 1"),
        makeExtTrack(id, "item-2", "Song 2"),
    });
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] {
        return backend->state() == PlaybackBackend::State::Playing;
    }, 5000));

    backend->advancePosition(20);
    const std::string sessionId = player.currentPlaybackSessionId();
    NT_VERIFY(!sessionId.empty());
    NT_WAIT(40);
    backend->advancePosition(60);

    // Correlate completed listen with active outbox session.
    const std::string listenId = TypeId::mint("listen").format();
    player.attachListenId(sessionId, listenId);
    auto corrOk = std::make_shared<std::optional<bool>>();
    fx.host->correlateSessionListen(id, sessionId, listenId, {},
        player.currentOccurrenceId(), player.activeSource().connectionId,
        [corrOk](bool ok, std::string) { *corrOk = ok; });
    NT_VERIFY(nt::waitFor([corrOk] { return corrOk->has_value() && **corrOk; }, 5000));

    // Output switch keeps the exact same logical sessionId and emits no EndReason::Replaced.
    player.resumeCurrentAfterOutputSwitch(0, 60, true);
    NT_COMPARE(player.currentPlaybackSessionId(), sessionId);
    NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    for (const auto &ev : capturedEvents) {
        NT_VERIFY(ev.endReason != PlaybackSessionEvent::EndReason::Replaced);
    }

    // Crash the helper mid-song -> active playback MUST NOT stop!
    fx.callAction(id, "crash", {});
    NT_VERIFY(nt::waitFor([&] { return fx.status(id)->state == ExtensionStatus::State::Stopped; }, 5000));
    NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    NT_VERIFY(nt::waitFor([&] { return fx.outboxEvents(id, /*unackedOnly=*/true).size() >= 1; }, 5000));

    // Gapless transition: trailing outgoing sample followed by successor 0ms MUST NOT spurious seeked!
    player.stop();
    capturedEvents.clear();
    Track localA; localA.path = "/tmp/local-a.flac"; localA.title = "A"; localA.durationMs = 10000;
    Track localB; localB.path = "/tmp/local-b.flac"; localB.title = "B"; localB.durationMs = 10000;
    player.setPathResolver([](const Track &t) { return t.path; });
    player.resetQueue({localA, localB});
    player.playAt(0);
    backend->advancePosition(9500);
    backend->triggerGaplessAdvance();
    // Stale outgoing trailing position (9800ms) then real successor baseline (50ms) and steady progress: zero seeked events!
    backend->advancePosition(9800);
    backend->advancePosition(50);
    backend->advancePosition(80);
    const bool hadSpuriousSeek = std::ranges::any_of(capturedEvents, [](const PlaybackSessionEvent &ev) {
        return ev.kind == PlaybackSessionEvent::Kind::Seeked;
    });
    NT_VERIFY(!hadSpuriousSeek);
    // Real user seek DOES Seeked.
    player.seekTo(5000);
    const bool hadRealSeek = std::ranges::any_of(capturedEvents, [](const PlaybackSessionEvent &ev) {
        return ev.kind == PlaybackSessionEvent::Kind::Seeked;
    });
    NT_VERIFY(hadRealSeek);
}

void ExtensionLeasesReportingTest::disableBehaviorAndBoundedShutdown()
{
    const std::string id = "example.disable";
    HostFixture fx;
    NT_VERIFY(fx.dir.isValid());
    NT_VERIFY(fx.addE1b(id, "no-ack"));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));

    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setPathResolver([](const Track &t) { return t.path; });
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    // Start provider playback -> helper running, active lease held, events unacked in outbox.
    player.resetQueue({makeExtTrack(id, "item-1", "Provider Song")});
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    backend->advancePosition(20);
    NT_VERIFY(nt::waitFor([&] { return fx.outboxEvents(id, true).size() >= 1; }, 5000));
    const std::int64_t helperPid = std::strtoll(trimAscii(readRawFile((fs::path(fx.stateDir(id)) / "pid").string())).c_str(), nullptr, 10);
    NT_VERIFY(helperPid > 0);
    const std::ptrdiff_t launchesBeforeDisable = std::ranges::count(readRawFile((fs::path(fx.stateDir(id)) / "launches").string()), '\n');

    // Disabling with backlog without acknowledge_backlog fails.
    NT_VERIFY(!fx.host->setEnabled(id, false, /*acknowledgeBacklog=*/false));
    NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);

    // Disabling with acknowledge_backlog: ends affected provider playback, records final Disabled event locally,
    // releases active leases, stops helper within bounded time, preserves outbox without re-contacting helper.
    NT_VERIFY(fx.host->setEnabled(id, false, /*acknowledgeBacklog=*/true));
    NT_COMPARE(backend->state(), PlaybackBackend::State::Stopped);
    NT_VERIFY(nt::waitFor([&] { return ::kill(static_cast<pid_t>(helperPid), 0) != 0; }, 5000));
    NT_VERIFY(nt::waitFor([&] {
        for (const auto &ev : fx.outboxEvents(id, true))
            if (nj::getString(ev, "reason") == "disabled") return true;
        return false;
    }, 5000));
    // New work rejected and disabled helper NOT relaunched.
    NT_COMPARE(std::ranges::count(readRawFile((fs::path(fx.stateDir(id)) / ("launches")).string()), '\n'), launchesBeforeDisable);
    NT_COMPARE(fx.stateOf(id), std::optional{ExtensionStatus::State::Disabled});

    // Unrelated local playback continues uninterrupted when an extension is disabled.
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));
    Track localTrack;
    localTrack.path = "/tmp/unrelated-local.flac";
    localTrack.title = "Local Song";
    player.resetQueue({localTrack});
    player.playAt(0);
    NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    NT_VERIFY(fx.host->setEnabled(id, false, /*acknowledgeBacklog=*/true));
    NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    NT_COMPARE(player.currentTrack().path, localTrack.path);
    player.stop();

    // Bounded shutdown: re-enable, start helper, shut down cleanly; no post-exit helper process,
    // and unacknowledged rows remain retained on restart (never fabricated upstream ack).
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));
    const std::int64_t secondPid = std::strtoll(trimAscii(readRawFile((fs::path(fx.stateDir(id)) / "pid").string())).c_str(), nullptr, 10);
    NT_VERIFY(secondPid > 0);
    const std::size_t unackedBeforeShutdown = fx.outboxEvents(id, true).size();
    NT_VERIFY(unackedBeforeShutdown >= 2);
    bool clean = false;
    player.setMediaResolver(nullptr);
    NT_VERIFY(fx.close(std::chrono::milliseconds(2000), &clean));
    NT_VERIFY(clean);
    NT_VERIFY(nt::waitFor([&] { return ::kill(static_cast<pid_t>(secondPid), 0) != 0; }, 5000));
    // Reopen outbox: every unacknowledged row is still unacknowledged!
    NT_VERIFY(fx.start());
    NT_COMPARE(fx.outboxEvents(id, true).size(), unackedBeforeShutdown);
}

void ExtensionLeasesReportingTest::libraryReadAndCommandTypedScopedAndIdempotent()
{
    const std::string id = "example.lib";
    const std::string foreignId = "example.foreign";

    HostFixture fx;
    NT_VERIFY(fx.dir.isValid());
    NT_VERIFY(fx.addE1b(id));
    NT_VERIFY(fx.start());

    // Initialize an isolated Core + History DomainCoordinator pair in fx.dir.
    const std::string canonicalRoot = canonicalOrString(fx.rootPath());
    AppPaths::Profile profile;
    profile.root = canonicalRoot;
    profile.data = (fs::path(canonicalRoot) / ("core-data")).string();
    profile.state = (fs::path(canonicalRoot) / ("core-state")).string();
    profile.cache = (fs::path(canonicalRoot) / ("core-cache")).string();
    profile.config = (fs::path(canonicalRoot) / ("core-config")).string();
    for (const auto &d : {profile.data, profile.state, profile.cache, profile.config}) {
        const std::string qd = d;
        { std::error_code mkEc_; fs::create_directories(qd, mkEc_); NT_VERIFY(!mkEc_); }
        NT_VERIFY(::chmod(qd.c_str(), 0700) == 0);
    }
    const auto gen = GenerationId::mint();
    const auto corePathRes = CorePath::checked(profile, gen);
    NT_VERIFY2(corePathRes.has_value(), corePathRes ? "" : corePathRes.error().detail.c_str());
    const auto histPathRes = HistoryPath::checked(profile, gen);
    NT_VERIFY2(histPathRes.has_value(), histPathRes ? "" : histPathRes.error().detail.c_str());

    std::optional<CoreResult<void>> coordReady;
    DomainCoordinator coordinator(*histPathRes, DomainOpen::InitializePair,
        [&](CoreResult<void> res) { coordReady = std::move(res); });
    NT_VERIFY(nt::waitFor([&] { return coordReady.has_value(); }, 5000));
    NT_VERIFY(coordReady->has_value());
    fx.host->bindCatalogueOwner(coordinator);

    const std::string ownedListing = TypeId::mint("listing").format();
    const std::string foreignListing = TypeId::mint("listing").format();
    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    Database library("fixture-library");
    PlaylistDatabase playlists("fixture-playlists");
    QueueSession session(player, library, playlists, *fx.settings, false);
    session.bindCore(coordinator);
    session.loadQueueState();
    Track localRow; localRow.path = "/fixture/private-local.flac"; localRow.title = "Private Local";
    Track foreignRow = makeExtTrack(foreignId, "foreign-item", "Foreign Track");
    Track ambiguous = makeExtTrack(id, "ambiguous", "Ambiguous", foreignListing);
    player.resetQueue({localRow, foreignRow, ambiguous});
    fx.host->setQueueBridge({
        .currentQueue = [&] { return player.queue(); },
        .beginEnqueue = [&](bool playNext) { return session.beginExtensionEnqueue(playNext); },
    });

    // Enable with connections only first (NO library.read / library.command / library.files).
    NT_VERIFY(fx.enableAndConnect(id, {"connections"}));
    const auto conn = fx.activeConnection(id);
    NT_VERIFY(conn.has_value());
    const std::string connId = conn->ref.id;

    // Seed Core with:
    // - ownedListing (instance: example.lib/<connId>/track/recording) -> accepted listing-of -> rec1
    // - file1 (locator: /music/secret/track1.flac) -> accepted file-of -> rec1
    // - foreignListing (instance: example.foreign/other-conn/track/recording) -> accepted listing-of -> rec2
    // - rec1 rating=80, preference=like; rec2 rating=60
    const std::string rec1 = TypeId::mint("recording").format();
    const std::string rec2 = TypeId::mint("recording").format();
    const std::string file1 = TypeId::mint("file").format();

    const auto submitSync = [&](muzaiten::domain::CoreCommand cmd) -> CoreResult<CoreCommandOutcome> {
        std::optional<CoreResult<CoreCommandOutcome>> out;
        auto req = coordinator.submit(coordinator.aliveToken(), std::move(cmd), [&](CoreResult<CoreCommandOutcome> r) { out = std::move(r); });
        if (!req) return std::unexpected(req.error());
        if (!nt::waitFor([&] { return out.has_value(); }, 5000))
            return std::unexpected(CoreError{CoreErrorCode::Cancelled, "Timed out waiting for coordinator"});
        return *out;
    };

    {
        auto coreSnap = CoreStore::open(*corePathRes);
        NT_VERIFY(coreSnap.has_value());
        const auto install = coreSnap->installation();
        NT_VERIFY(install.has_value());
        const auto nowMs = static_cast<std::uint64_t>(currentEpochMs());

        auto makeAnchor = [](std::string_view entityId) {
            auto m = object();
            setMember(m, "id", stringValue(entityId));
            return encodeRecord(m);
        };
        auto makeListing = [](std::string_view listingId, std::string_view instance, std::string_view key) {
            auto m = object();
            setMember(m, "id", stringValue(listingId));
            setMember(m, "scope", stringValue("account"));
            setMember(m, "service", stringValue("synthetic"));
            setMember(m, "key", stringValue(key));
            setMember(m, "instance", stringValue(instance));
            return encodeRecord(m);
        };
        auto makeFile = [](std::string_view fileId, std::string_view locator) {
            auto m = object();
            setMember(m, "id", stringValue(fileId));
            setMember(m, "locator", stringValue(locator));
            return encodeRecord(m);
        };
        auto makeAcceptedLink = [&](std::string_view from, std::string_view rel, std::string_view to) {
            auto m = object();
            setMember(m, "id", stringValue(TypeId::mint("link").format()));
            setMember(m, "origin", stringValue(install->writerOrigin));
            setMember(m, "from", stringValue(from));
            setMember(m, "relation", stringValue(rel));
            setMember(m, "to", stringValue(to));
            setMember(m, "state", stringValue("accepted"));
            setMember(m, "at", Value{nowMs});
            setMember(m, "supersedes", Value{Value::Array{}});
            return encodeRecord(m);
        };

        AdmitCatalogue batch;
        batch.origin = install->writerOrigin;
        batch.records.push_back({RecordKind::Recording, makeAnchor(rec1)});
        batch.records.push_back({RecordKind::Recording, makeAnchor(rec2)});
        batch.records.push_back({RecordKind::Listing, makeListing(ownedListing,
            id + "/" + connId + "/track/recording", "k1")});
        batch.records.push_back({RecordKind::Listing, makeListing(foreignListing,
            foreignId + "/foreign-conn/track/recording", "k2")});
        batch.records.push_back({RecordKind::File, makeFile(file1, "/music/secret/track1.flac")});
        batch.records.push_back({RecordKind::Link, makeAcceptedLink(ownedListing, "listing-of", rec1)});
        batch.records.push_back({RecordKind::Link, makeAcceptedLink(file1, "file-of", rec1)});
        batch.records.push_back({RecordKind::Link, makeAcceptedLink(foreignListing, "listing-of", rec2)});
        const auto seeded = submitSync({TypeId::mint("ext").format(), std::move(batch), {}});
        NT_VERIFY2(seeded.has_value(), seeded ? "" : seeded.error().detail.c_str());

        const auto rate1 = submitSync({TypeId::mint("edit").format(),
            EditAnnotation{install->listener, rec1, static_cast<std::int64_t>(nowMs), RatingEdit{80U}}, {}});
        NT_VERIFY(rate1.has_value());
        const auto pref1 = submitSync({TypeId::mint("edit").format(),
            EditAnnotation{install->listener, rec1, static_cast<std::int64_t>(nowMs), PreferenceEdit{Preference::Like}}, {}});
        NT_VERIFY(pref1.has_value());
        const auto rate2 = submitSync({TypeId::mint("edit").format(),
            EditAnnotation{install->listener, rec2, static_cast<std::int64_t>(nowMs), RatingEdit{60U}}, {}});
        NT_VERIFY(rate2.has_value());
    }

    // 1. Without library.read / library.command grants, both are refused with capability_denied.
    const auto deniedRead = fx.callAction(id, "lib-read", {{"query", "sources"}});
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(deniedRead, "error"), "code"), "capability_denied");
    const auto deniedCmd = fx.callAction(id, "lib-command", {
        {"operation_id", "op-denied"}, {"command", "enqueue"}, {"expected_revision", 0},
        {"args", nj::Json{{"items", nj::Json::array({nj::Json{{"item", "x"}, {"title", "X"}}})}}},
    });
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(deniedCmd, "error"), "code"), "capability_denied");

    // 2. Grant library.read + library.command (WITHOUT library.files).
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "library.read", "library.command"}));

    // Keep the live fallback in use until the bounded-read witnesses finish.
    const auto finishReadFixture = session.beginExtensionEnqueue(false);
    const auto fallback = fx.callAction(id, "lib-read", {{"query", "queue-occurrences"}});
    NT_VERIFY(fallback.contains("result"));
    NT_VERIFY(nj::getArrayOrEmpty(nj::getObjectOrEmpty(fallback, "result"), "items").empty());

    const std::vector<Track> originalQueue = player.queue();
    auto large = makeExtTrack(id, "large", repeatStr("\xe7\x95\x8c", 12000));
    large.extensionConnectionId = fx.activeConnection(id)->ref.id;
    std::vector<Track> queue(128, ambiguous);
    queue.insert(queue.end(), 64, large);
    player.resetQueue(queue);
    const auto pageLog = (fs::path(fx.stateDir(id)) / ("library-pages.jsonl")).string();
    const nj::Json queueRead{{"query", "queue-occurrences"}, {"limit", 64}, {"_capture", true}};
    fx.callAction(id, "lib-read", queueRead);
    NT_COMPARE(readJsonl(pageLog).size(), 1);
    const auto emptyPage = nj::getObjectOrEmpty(readJsonl(pageLog).back(), "result");
    NT_VERIFY(nj::getArrayOrEmpty(emptyPage, "items").empty());
    NT_VERIFY(!nj::getString(emptyPage, "next").empty());
    auto continuation = queueRead;
    continuation["cursor"] = nj::getValue(emptyPage, "next");
    fx.callAction(id, "lib-read", continuation);
    NT_COMPARE(readJsonl(pageLog).size(), 2);
    const auto bigPage = nj::getObjectOrEmpty(readJsonl(pageLog).back(), "result");
    const auto bigItems = nj::getArrayOrEmpty(bigPage, "items");
    NT_VERIFY(!bigItems.empty() && bigItems.size() < 64);
    NT_VERIFY(nj::dumpJson(bigPage).size() < 530 * 1024);
    NT_VERIFY(!nj::getString(bigPage, "next").empty());
    const auto canceledRead = fx.callAction(id, "lib-read", {{"query", "queue-occurrences"}, {"_cancel", true}});
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(canceledRead, "error"), "code"), "canceled");
    player.resetQueue(originalQueue);
    finishReadFixture(nullptr);
    auto saved = std::make_shared<std::optional<bool>>();
    session.flushCoreQueue([saved](bool ok) { *saved = ok; });
    NT_VERIFY(nt::waitFor([saved] { return saved->value_or(false); }));

    // Raw SQL / invalid query refused.
    const auto badQuery = fx.callAction(id, "lib-read", {{"query", "SELECT * FROM entity"}});
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(badQuery, "error"), "code"), "invalid_library_request");

    // sources on owned listing returns file1 WITHOUT locator.
    const auto srcNoFiles = fx.callAction(id, "lib-read", {
        {"query", "sources"}, {"listings", nj::Json::array({ownedListing})},
    });
    NT_VERIFY(srcNoFiles.contains("result"));
    const auto srcItems = nj::getArrayOrEmpty(nj::getObjectOrEmpty(srcNoFiles, "result"), "items");
    bool sawFile1WithoutLocator = false;
    for (const auto &v : srcItems) {
        const auto obj = v;
        if (nj::getString(obj, "source") == file1) {
            NT_VERIFY(!obj.contains("locator"));
            sawFile1WithoutLocator = true;
        }
        NT_VERIFY(nj::getString(obj, "source") != foreignListing);
    }
    NT_VERIFY(sawFile1WithoutLocator);

    // Requesting file locators without library.files fails with capability_denied.
    const auto deniedFiles = fx.callAction(id, "lib-read", {
        {"query", "sources"},
        {"listings", nj::Json::array({ownedListing})},
        {"include_file_locators", true},
    });
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(deniedFiles, "error"), "code"), "capability_denied");

    // Querying foreign listing fails with scope_denied.
    const auto foreignSrc = fx.callAction(id, "lib-read", {
        {"query", "sources"}, {"listings", nj::Json::array({foreignListing})},
    });
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(foreignSrc, "error"), "code"), "scope_denied");

    // personal on owned listing returns rating=80 & preference=like; unowned rec2 fails with scope_denied.
    const auto persOwned = fx.callAction(id, "lib-read", {
        {"query", "personal"}, {"listings", nj::Json::array({ownedListing})},
    });
    NT_VERIFY(persOwned.contains("result"));
    const auto persItems = nj::getArrayOrEmpty(nj::getObjectOrEmpty(persOwned, "result"), "items");
    NT_COMPARE(persItems.size(), 1);
    NT_COMPARE(nj::getInt(nj::getObjectOrEmpty(persItems.front(), "rating"), "score"), 80);
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(persItems.front(), "preference"), "value"), "like");

    const auto persForeign = fx.callAction(id, "lib-read", {
        {"query", "personal"}, {"subjects", nj::Json::array({rec2})},
    });
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(persForeign, "error"), "code"), "scope_denied");

    // 3. library.command enqueue: revision precondition, artwork & attribution propagation, URL refusal.
    const std::int64_t rev0 = nj::getInt64(nj::getObjectOrEmpty(persOwned, "result"), "revision");
    const auto staleEnqueue = fx.callAction(id, "lib-command", {
        {"operation_id", "op-stale"}, {"command", "enqueue"}, {"expected_revision", rev0 + 99},
        {"args", nj::Json{{"items", nj::Json::array({nj::Json{{"item", "q1"}, {"title", "Q1"}}})}}},
    });
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(staleEnqueue, "error"), "code"), "stale_revision");

    const auto urlEnqueue = fx.callAction(id, "lib-command", {
        {"operation_id", "op-url"}, {"command", "enqueue"}, {"expected_revision", rev0},
        {"args", nj::Json{{"items", nj::Json::array({nj::Json{
            {"item", "https://evil.example/stream"}, {"title", "Evil"}}})}}},
    });
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(urlEnqueue, "error"), "code"), "invalid_library_request");

    const nj::Json enqueuePayload{
        {"operation_id", "op-enq-1"}, {"command", "enqueue"}, {"expected_revision", rev0},
        {"args", nj::Json{{"items", nj::Json::array({
            nj::Json{{"item", "q1"}, {"listing", ownedListing},
                        {"title", "Enqueued 1"}, {"artist", "Art 1"},
                        {"source_attribution", "Label One"},
                        {"artwork", nj::Json{{"ref", "art-q1"}, {"sha256", std::string(64, 'b')},
                                                   {"width", 500}, {"height", 500}}}},
            nj::Json{{"item", "q2"}, {"title", "Enqueued 2"}, {"artist", "Art 2"}},
        })}}},
    };
    // Cancel through the wire after the production coordinator reports the
    // commit, before the command's live projection callback can execute.
    const auto cancelMarker = (fs::path(fx.stateDir(id)) / ("cancel-enqueue")).string();
    const auto cancelReply = (fs::path(fx.stateDir(id)) / ("enqueue-cancel-reply")).string();
    bool canceledAtCommit = false;
    coordinator.observeQueueChanges(coordinator.aliveToken(), [&](bool snapshots) {
        if (snapshots || canceledAtCommit) return;
        NT_VERIFY(touchFile(cancelMarker));
        NT_VERIFY(nt::waitFor([&] { return nt::fileExists(cancelReply); }, 1800));
        canceledAtCommit = true;
        // A native save can run here while the durable append is waiting to
        // reach the player. It must wait until the new rows join the live copy.
        session.saveQueueState();
    });
    auto canceledPayload = enqueuePayload;
    canceledPayload["_cancel_after_commit"] = true;
    const auto canceled = fx.callAction(id, "lib-command", canceledPayload);
    NT_VERIFY(canceledAtCommit);
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(canceled, "error"), "code"), "canceled");
    NT_COMPARE(player.queue().size(), 5);
    const auto replay = fx.callAction(id, "lib-command", enqueuePayload);
    NT_VERIFY2(replay.contains("result"), nj::dumpJson(replay).c_str());
    const auto enqRes = nj::getObjectOrEmpty(replay, "result");
    NT_VERIFY(nj::getBool(enqRes, "replayed"));
    const auto occIds = nj::getArrayOrEmpty(enqRes, "occurrences");
    NT_COMPARE(occIds.size(), 2);
    NT_COMPARE(player.queue().size(), 5);
    NT_COMPARE(player.queue().at(3).queueOccurrenceId, nj::getStringOr(occIds.at(0)));
    NT_COMPARE(player.queue().at(3).extensionArtworkRef, "art-q1");
    NT_COMPARE(player.queue().at(3).sourceAttribution, "Label One");
    NT_COMPARE(player.queue().at(4).queueOccurrenceId, nj::getStringOr(occIds.at(1)));
    saved->reset();
    session.flushCoreQueue([saved](bool ok) { *saved = ok; });
    NT_VERIFY(nt::waitFor([saved] { return saved->value_or(false); }));
    {
        const auto store = CoreStore::open(*corePathRes);
        NT_VERIFY(store.has_value());
        const auto current = store->currentQueue();
        NT_VERIFY(current && *current);
        NT_COMPARE((*current)->occurrences.size(), 5);
    }

    // queue-occurrences read with limit=1 + cursor paging returns ONLY our 2 owned occurrences (excludes local & foreign).
    const auto page1 = fx.callAction(id, "lib-read", {{"query", "queue-occurrences"}, {"limit", 1}});
    NT_VERIFY(page1.contains("result"));
    const auto p1Res = nj::getObjectOrEmpty(page1, "result");
    NT_COMPARE(nj::getArrayOrEmpty(p1Res, "items").size(), 1);
    NT_COMPARE(nj::getString(nj::getArrayOrEmpty(p1Res, "items").front(), "occurrence"), nj::getStringOr(occIds.at(0)));
    const std::string cursor1 = nj::getString(p1Res, "next");
    NT_VERIFY(!cursor1.empty());

    const auto page2 = fx.callAction(id, "lib-read", {
        {"query", "queue-occurrences"}, {"limit", 1}, {"cursor", cursor1},
    });
    const auto p2Res = nj::getObjectOrEmpty(page2, "result");
    NT_COMPARE(nj::getArrayOrEmpty(p2Res, "items").size(), 1);
    NT_COMPARE(nj::getString(nj::getArrayOrEmpty(p2Res, "items").front(), "occurrence"), nj::getStringOr(occIds.at(1)));
    NT_VERIFY(nj::getValue(p2Res, "next").is_null());

    // Reusing consumed cursor returns stale_cursor.
    const auto reusedCursor = fx.callAction(id, "lib-read", {
        {"query", "queue-occurrences"}, {"limit", 1}, {"cursor", cursor1},
    });
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(reusedCursor, "error"), "code"), "stale_cursor");

    // 4. library.command propose-link: lands strictly as Candidate with evidence, NEVER auto-accepted!
    const std::int64_t rev1 = nj::getInt64(p2Res, "revision");
    const nj::Json proposePayload{
        {"operation_id", "op-link-1"}, {"command", "propose-link"}, {"expected_revision", rev1},
        {"args", nj::Json{
            {"listing", ownedListing},
            {"recording", rec2},
            {"evidence", nj::Json{{"isrc", "USRC17607839"}, {"confidence", 95}}},
        }},
    };
    const auto propOk = fx.callAction(id, "lib-command", proposePayload);
    NT_VERIFY2(propOk.contains("result"), nj::dumpJson(propOk).c_str());
    const auto propRes = nj::getObjectOrEmpty(propOk, "result");
    NT_COMPARE(nj::getString(propRes, "state"), "candidate");
    NT_COMPARE(nj::getBool(propRes, "replayed"), false);
    const std::string mintedLink = nj::getString(propRes, "link");
    const std::string mintedEvidence = nj::getString(propRes, "evidence");
    NT_VERIFY(mintedLink.starts_with("link_"));
    NT_VERIFY(mintedEvidence.starts_with("evidence_"));

    // Verify in Core directly: LinkState::Candidate, and NOT in accepted recordingSources(rec2).
    {
        auto coreSnap = CoreStore::open(*corePathRes);
        NT_VERIFY(coreSnap.has_value());
        const auto heads = coreSnap->linkHeads({ownedListing, "listing-of", EntityTarget{rec2}});
        NT_VERIFY(heads.has_value());
        NT_COMPARE(heads->state, LinkState::Candidate);
        const auto sources = coreSnap->recordingSources(rec2);
        NT_VERIFY(sources.has_value());
        for (const auto &s : *sources) NT_VERIFY(s.id != ownedListing);
    }

    // Exact replay returns replayed=true with identical link/evidence.
    const auto replayProp = fx.callAction(id, "lib-command", proposePayload);
    NT_VERIFY(replayProp.contains("result"));
    NT_COMPARE(nj::getBool(nj::getObjectOrEmpty(replayProp, "result"), "replayed"), true);
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(replayProp, "result"), "link"), mintedLink);
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(replayProp, "result"), "evidence"), mintedEvidence);

    // Changed payload under same operation_id fails with command_conflict.
    nj::Json conflictPayload = proposePayload;
    auto cArgs = nj::getObjectOrEmpty(conflictPayload, "args");
    cArgs["evidence"] = nj::Json{{"isrc", "DIFFERENT"}};
    conflictPayload["args"] = cArgs;
    const auto conflictRes = fx.callAction(id, "lib-command", conflictPayload);
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(conflictRes, "error"), "code"), "command_conflict");

    // propose-link on foreign listing fails with scope_denied.
    const auto rev2 = nj::getInt64(propRes, "revision");
    const auto foreignLink = fx.callAction(id, "lib-command", {
        {"operation_id", "op-foreign-link"}, {"command", "propose-link"}, {"expected_revision", rev2},
        {"args", nj::Json{
            {"listing", foreignListing},
            {"recording", rec1},
            {"evidence", nj::Json{{"note", "nope"}}},
        }},
    });
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(foreignLink, "error"), "code"), "scope_denied");

    // 5. Grant optional-only library.files -> file locators now returned when requested!
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "library.read", "library.command", "library.files"}));
    const auto srcWithFiles = fx.callAction(id, "lib-read", {
        {"query", "sources"},
        {"listings", nj::Json::array({ownedListing})},
        {"include_file_locators", true},
    });
    NT_VERIFY(srcWithFiles.contains("result"));
    bool sawLocator = false;
    for (const auto &v : nj::getArrayOrEmpty(nj::getObjectOrEmpty(srcWithFiles, "result"), "items")) {
        const auto obj = v;
        if (nj::getString(obj, "source") == file1) {
            NT_COMPARE(nj::getString(obj, "locator"), "/music/secret/track1.flac");
            sawLocator = true;
        }
    }
    NT_VERIFY(sawLocator);

    const auto coreFile = selectedDatabase(profile, gen, "core.sqlite");
    const std::string listingBodyQuery = "SELECT body FROM record WHERE rid=(SELECT rid FROM identity WHERE public_id=?)";
    const std::string updateListing = "UPDATE record SET body=? WHERE rid=(SELECT rid FROM identity WHERE public_id=?)";
    const auto ownedId = ownedListing;
    {
        const auto originalBody = outboxQuery(coreFile, listingBodyQuery, {ownedId}).toBytes();
        NT_VERIFY(!originalBody.empty());
        NT_VERIFY(outboxQuery(coreFile, updateListing, {SqlArg::blob(std::string(65 * 1024, '\0')), ownedId}).isValid());
        auto restoreListing = nt::makeScopeGuard([&] { outboxQuery(coreFile, updateListing, {SqlArg::blob(originalBody), ownedId}); });
        const auto refused = fx.callAction(id, "lib-read", {{"query", "queue-occurrences"}, {"limit", 1}});
        NT_VERIFY(!refused.contains("result"));
        NT_COMPARE(nj::getString(nj::getObjectOrEmpty(refused, "error"), "code"), "resource_limit");
        NT_VERIFY(outboxQuery(coreFile, updateListing, {SqlArg::blob(originalBody), ownedId}).isValid());
        restoreListing.dismiss();
    }
    const auto nativeOrder = [&] {
        std::vector<std::string> order;
        for (const auto &track : player.queue()) order.push_back(track.queueOccurrenceId);
        return order;
    };
    const auto storedOrder = [&] {
        std::vector<std::string> order;
        auto store = CoreStore::open(*corePathRes);
        if (store) {
            const auto current = store->currentQueue();
            if (current && *current) for (const auto &row : (*current)->occurrences)
                order.push_back(std::string(textMember(row.body, "id")));
        }
        return order;
    };
    {
        const auto before = nativeOrder();
        NT_COMPARE(storedOrder(), before);
        auto interrupted = enqueuePayload;
        interrupted["operation_id"] = "op-lost-publication";
        {
            const auto store = CoreStore::open(*corePathRes);
            NT_VERIFY(store);
            const auto initial = store->installation();
            NT_VERIFY(initial);
            interrupted["expected_revision"] = static_cast<std::int64_t>(initial->frontier);
        }
        WitnessFault fault(coreFile);
        NT_VERIFY(fault.block());
        const auto failed = fx.callAction(id, "lib-command", interrupted);
        const auto committed = storedOrder();
        NT_COMPARE(committed.size(), before.size() + 2);
        NT_COMPARE((std::vector<std::string>(committed.begin(), committed.begin() + static_cast<std::ptrdiff_t>(before.size()))), before);
        NT_COMPARE(nativeOrder(), committed);
        NT_COMPARE(nj::getString(nj::getObjectOrEmpty(failed, "error"), "code"), "storage_unavailable");
        NT_VERIFY(fault.restore());

        player.moveRows({static_cast<int>(committed.size() - 1)}, 0);
        player.removeRows({static_cast<int>(committed.size() - 1)});
        const auto edited = nativeOrder();
        NT_COMPARE(edited.front(), committed.back());
        NT_VERIFY(!vecContains(edited, committed.at(committed.size() - 2)));

        // Replay while the timer still owes the native remove and reorder.
        const auto exact = nj::getObjectOrEmpty(fx.callAction(id, "lib-command", interrupted), "result");
        NT_VERIFY(nj::getBool(exact, "replayed"));
        NT_COMPARE(nj::getArrayOrEmpty(exact, "occurrences"),
            (nj::Json::array({committed.at(committed.size() - 2), committed.back()})));
        NT_COMPARE(nativeOrder(), edited);
        saved->reset();
        session.flushCoreQueue([saved](bool ok) { *saved = ok; });
        NT_TRY_VERIFY(saved->has_value());
        NT_VERIFY(**saved);
        NT_COMPARE(storedOrder(), edited);

        const auto installed = CoreStore::open(*corePathRes);
        NT_VERIFY(installed);
        const auto liveRevision = installed->installation();
        NT_VERIFY(liveRevision);
        const auto rejected = fx.callAction(id, "lib-command", {
            {"operation_id", "op-definitive-rejection"}, {"command", "enqueue"},
            {"expected_revision", static_cast<std::int64_t>(liveRevision->frontier)},
            {"args", nj::Json{{"items", nj::Json::array({nj::Json{{"item", "foreign"},
                {"listing", foreignListing}, {"title", "Foreign"}}})}}},
        });
        NT_COMPARE(nj::getString(nj::getObjectOrEmpty(rejected, "error"), "code"), "scope_denied");
        NT_COMPARE(nativeOrder(), edited);
        NT_COMPARE(storedOrder(), edited);
    }

    // Interleave a native edit between the extension commit and its live projection.
    // Only an append keeps the queue that admitted the two committed rows.
    for (const bool replace : {true, false}) {
        const auto before = nativeOrder();
        const auto admittedId = session.queueId();
        NT_VERIFY(!admittedId.empty());
        const auto native = makeExtTrack(id, replace ? "native-replacement" : "native-append");
        fx.host->setQueueBridge({
            .currentQueue = [&] { return player.queue(); },
            .beginEnqueue = [&, replace, native](bool next) {
                auto project = session.beginExtensionEnqueue(next);
                return [&, replace, native, project = std::move(project)](const CoreCommandOutcome *outcome) {
                    NT_VERIFY(outcome);
                    NT_COMPARE(outcome->committedQueueKey, session.queueId());
                    NT_COMPARE(outcome->committedQueueAppend.size(), std::size_t{2});
                    if (replace) {
                        session.markQueueAsSpontaneous({}, /*preserveGenerated=*/false);
                        player.resetQueue({native}, 0);
                    } else {
                        session.markQueueAsSpontaneous();
                        player.appendTracks({native});
                    }
                    const auto nativeId = session.queueId();
                    project(outcome);
                    NT_COMPARE(session.queueId(), nativeId);
                };
            },
        });
        auto outgoing = enqueuePayload;
        outgoing["operation_id"] = replace ? "op-replaced-during-publication" : "op-appended-during-publication";
        const auto current = CoreStore::open(*corePathRes);
        NT_VERIFY(current);
        const auto installation = current->installation();
        NT_VERIFY(installation);
        outgoing["expected_revision"] = static_cast<std::int64_t>(installation->frontier);
        const auto reply = fx.callAction(id, "lib-command", outgoing);
        NT_VERIFY2(reply.contains("result"), nj::dumpJson(reply).c_str());
        if (replace) {
            NT_VERIFY(!session.queueId().empty());
            NT_VERIFY(session.queueId() != admittedId);
            NT_COMPARE(player.queue().size(), std::size_t(1));
            NT_COMPARE(player.queue().front().path, native.path);
        } else {
            NT_COMPARE(session.queueId(), admittedId);
            const auto ids = nj::getArrayOrEmpty(nj::getObjectOrEmpty(reply, "result"), "occurrences");
            NT_COMPARE(ids.size(), 2);
            NT_COMPARE(player.queue().size(), static_cast<std::size_t>(before.size() + 3));
            const auto &appended = player.queue().at(before.size());
            NT_COMPARE(appended.path, native.path);
            auto expectedOrder = before;
            expectedOrder.push_back(appended.queueOccurrenceId);
            expectedOrder.push_back(nj::getStringOr(ids.at(0)));
            expectedOrder.push_back(nj::getStringOr(ids.at(1)));
            NT_COMPARE(nativeOrder(), expectedOrder);
        }
        saved->reset();
        session.flushCoreQueue([saved](bool ok) { *saved = ok; });
        NT_TRY_VERIFY(saved->value_or(false));
        NT_COMPARE(storedOrder(), nativeOrder());
    }

    // A row added by listing alone reports the service's key, before and after the queue is saved.
    {
        const auto snapshot = CoreStore::open(*corePathRes);
        NT_VERIFY(snapshot);
        const auto installation = snapshot->installation();
        NT_VERIFY(installation);
        fx.host->setQueueBridge({
            .currentQueue = [&] { return player.queue(); },
            .beginEnqueue = [&](bool playNext) { return session.beginExtensionEnqueue(playNext); },
        });
        const auto added = fx.callAction(id, "lib-command", {
            {"operation_id", "op-listing-only"}, {"command", "enqueue"},
            {"expected_revision", static_cast<std::int64_t>(installation->frontier)},
            {"args", nj::Json{{"items", nj::Json::array({nj::Json{
                {"listing", ownedListing}, {"title", "By listing"}}})}}},
        });
        NT_VERIFY2(added.contains("result"), nj::dumpJson(added).c_str());
        const auto occurrence = nj::getStringOr(
            nj::getArrayOrEmpty(nj::getObjectOrEmpty(added, "result"), "occurrences").at(0));
        const auto reportedItem = [&]() -> std::string {
            const auto read = fx.callAction(id, "lib-read", {{"query", "queue-occurrences"}, {"limit", 64}});
            for (const auto &row : nj::getArrayOrEmpty(nj::getObjectOrEmpty(read, "result"), "items"))
                if (nj::getString(row, "occurrence") == occurrence) return nj::getString(row, "item");
            return "row not returned: " + nj::dumpJson(read);
        };
        NT_COMPARE(reportedItem(), std::string("k1"));
        saved->reset();
        session.flushCoreQueue([saved](bool ok) { *saved = ok; });
        NT_TRY_VERIFY(saved->value_or(false));
        NT_COMPARE(reportedItem(), std::string("k1"));
    }

    bool closed = false;
    coordinator.close([&] { closed = true; });
    NT_VERIFY(nt::waitFor([&] { return closed; }, 5000));
    const auto refused = fx.callAction(id, "lib-command", proposePayload);
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(refused, "error"), "code"), "storage_unavailable");
}

void ExtensionLeasesReportingTest::libraryReadRetiresQueuedAndRunningWork()
{
    const std::string id = "example.cancel-read";
    HostFixture fx;
    NT_VERIFY(fx.addE1b(id));
    NT_VERIFY(fx.start());
    auto profile = AppPaths::Profile{};
    profile.root = canonicalOrString(fx.rootPath());
    profile.data = fx.filePath("core-data");
    profile.state = fx.filePath("core-state");
    profile.cache = fx.filePath("core-cache");
    profile.config = fx.filePath("core-config");
    for (const auto &dir : {profile.data, profile.state, profile.cache, profile.config}) {
        const std::string qdir = dir;
        { std::error_code mkEc_; fs::create_directories(qdir, mkEc_); NT_VERIFY(!mkEc_); }
        NT_VERIFY(::chmod(qdir.c_str(), 0700) == 0);
    }
    const auto path = HistoryPath::checked(profile, GenerationId::mint());
    NT_VERIFY(path);
    std::optional<CoreResult<void>> ready;
    DomainCoordinator owner(*path, DomainOpen::InitializePair, [&](auto result) { ready = std::move(result); });
    NT_TRY_VERIFY(ready.has_value());
    NT_VERIFY(*ready);
    fx.host->bindCatalogueOwner(owner);
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "library.read"}));

    const nj::Json query{{"query", "queue-occurrences"}};
    const auto error = [](const nj::Json &reply) { return nj::getString(nj::getObjectOrEmpty(reply, "error"), "code"); };
    auto &pool = nj::ThreadPool::global();
    {
        auto blocker = std::make_shared<QueueReadBarrier>();
        const std::size_t workers = pool.workerCount();
        const auto release = nt::makeScopeGuard([&] {
            blocker->resume.release(static_cast<std::ptrdiff_t>(workers));
            pool.waitForIdle();
        });
        for (std::size_t i = 0; i < workers; ++i) {
            NT_VERIFY(pool.submitDetached([blocker] {
                blocker->entered.release();
                (void)blocker->resume.try_acquire_for(std::chrono::milliseconds(5000));
            }));
        }
        for (std::size_t i = 0; i < workers; ++i) {
            NT_VERIFY(blocker->entered.try_acquire_for(std::chrono::milliseconds(1000)));
        }
        auto canceled = query;
        canceled["_cancel"] = true;
        NT_COMPARE(error(fx.callAction(id, "lib-read", canceled)), "canceled");
        NT_COMPARE(error(fx.callAction(id, "lib-read", canceled)), "canceled");
    }
    NT_VERIFY(nj::hasField(fx.callAction(id, "lib-read", query), "result"));

    QueueReadBarrier gate;
    queueReadBarrier = &gate;
    const auto stopTrace = nt::makeScopeGuard([&] {
        gate.resume.release();
        pool.waitForIdle();
        queueReadBarrier = nullptr;
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(traceQueueRead));
    });
    NT_COMPARE(sqlite3_auto_extension(reinterpret_cast<void (*)()>(traceQueueRead)), SQLITE_OK);
    const auto cancelRunning = [&](const std::string &marker) {
        nj::NativeTimer notify;
        bool hit = false;
        notify.onTimeout([&] {
            if (gate.entered.try_acquire()) {
                hit = touchFile((fs::path(fx.stateDir(id)) / marker).string());
                notify.stop();
            }
        });
        notify.start(1);
        gate.armed = true;
        auto canceled = query;
        canceled["_cancel_marker"] = marker;
        const auto reply = fx.callAction(id, "lib-read", canceled);
        notify.stop();
        return hit ? error(reply) : std::string("worker-did-not-enter");
    };
    NT_COMPARE(cancelRunning("cancel-active-read"), "canceled");
    NT_COMPARE(error(fx.callAction(id, "lib-read", query)), "extension_busy");
    gate.resume.release();
    NT_TRY_VERIFY(nj::hasField(fx.callAction(id, "lib-read", query), "result"));
    NT_COMPARE(cancelRunning("cancel-before-shutdown"), "canceled");
    bool clean = false;
    bool blockedAtRelease = false;
    nj::NativeTimer releaseTimer;
    releaseTimer.setSingleShot(true);
    releaseTimer.onTimeout([&] {
        blockedAtRelease = gate.blocked;
        gate.resume.release();
    });
    releaseTimer.start(1300);
    nj::ElapsedTimer shutdownTime;
    shutdownTime.start();
    NT_VERIFY(fx.close(std::chrono::milliseconds(1000), &clean));
    NT_VERIFY(!clean);
    NT_VERIFY(shutdownTime.elapsedMs() >= 1000);
    NT_VERIFY(blockedAtRelease);
    pool.waitForIdle();
}

void ExtensionLeasesReportingTest::redactionReservedCapabilitiesAndV1Compatibility()
{
    const std::string id = "example.redact";
    const std::string reservedReq = "example.reservedreq";
    const std::string reservedOpt = "example.reservedopt";
    const std::string undeclared = "example.undeclared";
    const std::string v1Only = "example.v1only";

    HostFixture fx;
    NT_VERIFY(fx.dir.isValid());
    NT_VERIFY(fx.addE1b(id));
    NT_VERIFY(fx.addE1b(reservedReq, {}, {"actions", "operations"}, {}));
    NT_VERIFY(fx.addE1b(reservedOpt, {}, {"actions", "media.resolve", "playback.report"}, {"operations", "ui.surface"}));
    NT_VERIFY(fx.addE1b(undeclared, "undeclared-grant", {"actions", "media.resolve", "playback.report"}, {}));
    NT_VERIFY(fx.addV1RequiredOnly(v1Only));
    NT_VERIFY(fx.start());

    // 1. Reserved capabilities: operations & ui.surface refused as required and NEVER advertised/granted as optional.
    NT_VERIFY(!fx.host->setEnabled(reservedReq, true));
    NT_COMPARE(fx.stateOf(reservedReq), std::optional{ExtensionStatus::State::Refused});
    NT_VERIFY(fx.host->setEnabled(reservedOpt, true));
    NT_VERIFY(!vecContains(fx.status(reservedOpt)->granted, "operations"));
    NT_VERIFY(!vecContains(fx.status(reservedOpt)->granted, "ui.surface"));
    NT_VERIFY(!vecContains(fx.status(reservedOpt)->availableOptional, "operations"));
    NT_VERIFY(!vecContains(fx.status(reservedOpt)->availableOptional, "ui.surface"));

    // 2. Negative control: helper echoing undeclared grant fails handshake.
    NT_VERIFY(fx.host->setEnabled(undeclared, true));
    const auto badHandshake = fx.callAction(undeclared, "lib-read", {});
    NT_VERIFY(badHandshake.contains("action_error"));

    // 3. Redaction: play secret URL and loopback-gateway URL; verify ZERO leakage in IPC, Track,
    //    QueueSession snapshot, outbox SQLite, and host.log.
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));
    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    MprisService mpris(/*registerImmediately=*/false);
    player.resetQueue({
        makeExtTrack(id, "track-secret-url", "Secret Track"),
        makeExtTrack(id, "track-gateway", "Gateway Track"),
    });
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    mpris.setTrack(player.currentTrack());
    const std::string mprisMeta1 = nj::dumpJson(mpris.metadata());
    const std::string mprisJson1 = mpris.currentTrackJson();
    backend->advancePosition(20);
    player.next();
    NT_VERIFY(nt::waitFor([&] {
        return player.queueIndex() == 1 && backend->state() == PlaybackBackend::State::Playing;
    }, 5000));
    mpris.setTrack(player.currentTrack());
    const std::string mprisMeta2 = nj::dumpJson(mpris.metadata());
    const std::string mprisJson2 = mpris.currentTrackJson();
    backend->advancePosition(20);
    player.stop();
    NT_VERIFY(nt::waitFor([&] { return fx.outboxEvents(id).size() >= 4; }, 5000));

    const std::string ipcBytes = nj::dumpJson(fx.host->handleIpc("extensions-status", muzaiten::native::Json::object()));
    const std::string snapBytes = nj::dumpJson(QueueSession::snapshotTrackToJson(player.currentTrack(), true));
    const std::string logBytes = readRawFile((fs::path(fx.cacheDir(id)) / ("host.log")).string());
    const std::string outboxBytes = readRawFile(fx.paths.outboxPath) + readRawFile(fx.paths.outboxPath + "-wal");
    const auto events = fx.outboxEvents(id);
    for (const auto &event : events) {
        const auto correlation = nj::getString(event, "lease");
        NT_VERIFY(isValidCanonicalUuid(correlation));
    }

    const std::vector<std::string> forbidden{
        "lease-1",
        "lease-2",
        "SECRET_STREAM_TOKEN_777",
        "SECRET_GW_TOKEN_999",
        "cdn.example.invalid",
        "127.0.0.1:18080",
    };
    for (const auto &secret : forbidden) {
        NT_VERIFY2(ipcBytes.find(secret) == std::string::npos, secret.c_str());
        NT_VERIFY2(snapBytes.find(secret) == std::string::npos, secret.c_str());
        NT_VERIFY2(mprisMeta1.find(secret) == std::string::npos, secret.c_str());
        NT_VERIFY2(mprisJson1.find(secret) == std::string::npos, secret.c_str());
        NT_VERIFY2(mprisMeta2.find(secret) == std::string::npos, secret.c_str());
        NT_VERIFY2(mprisJson2.find(secret) == std::string::npos, secret.c_str());
        NT_VERIFY2(logBytes.find(secret) == std::string::npos, secret.c_str());
        NT_VERIFY2(outboxBytes.find(secret) == std::string::npos, secret.c_str());
    }

    // 4. Required-only v1 helper compatibility: resolves, plays, and reports without lease/connections grants.
    NT_VERIFY(fx.host->setEnabled(v1Only, true));
    player.resetQueue({makeExtTrack(v1Only, "fixture", "Legacy V1")});
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    backend->advancePosition(20);
    NT_VERIFY(!player.activeSource().lease.valid());
    player.stop();
    NT_VERIFY(nt::waitFor([&] { return fx.status(v1Only)->outboxBacklog == 0 && !fx.outboxEvents(v1Only).empty(); }, 5000));
}

void ExtensionLeasesReportingTest::listenTrackerUpdateDurationShortensThreshold()
{
    ListenTracker tracker;
    nt::SignalSpy reached(tracker.listenReached);
    Track extTrack;
    extTrack.path = "muzaiten-ext://org.muzaiten.ytm/item/abc123";
    extTrack.title = "Unknown Upfront Duration";
    extTrack.artistName = "Artist";
    extTrack.durationMs = 0; // Missing upfront duration defaults to 240s threshold.
    tracker.resumeTrack(extTrack, 75000, true);
    NT_COMPARE(reached.count(), 0);
    // Real duration arrives from GStreamer (140s -> 70s threshold); 75s elapsed now qualifies.
    tracker.updateDuration(140000);
    NT_COMPARE(reached.count(), 1);
    const auto emitted = reached.arg<0>(0);
    NT_COMPARE(emitted.durationMs, std::int64_t{140000});
    // Subsequent duration jitter must not duplicate the listen.
    tracker.updateDuration(142000);
    NT_COMPARE(reached.count(), 1);
}

// Runs slightly over 1 s (~1.1 s) because it exercises five offline Python helper
// launches (direct ExtensionProcess, raw JSONL deadline expiry, and three full
// ExtensionHost cold-start cycles across SessionMemory and Keyring backends).

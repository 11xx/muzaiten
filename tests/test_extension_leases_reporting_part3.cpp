#include "test_extension_leases_reporting_common.h"

using namespace ext_leases_test;

void ExtensionLeasesReportingTest::restoreAfterHelloTimeout_data()
{
    nt::addRow("saved-account", true, false);
    nt::addRow("connectionless", false, false);
    nt::addRow("pause-during-retry", false, true);
}

void ExtensionLeasesReportingTest::restoreAfterHelloTimeout()
{
    const auto [scoped, pauseDuringRetry] = nt::fetch<bool, bool>();
    const std::string id = "example.restore";
    HostFixture fx;
    fx.timing.maintenanceMs = 50;
    NT_VERIFY(fx.addE1b(id, "miss-hello"));
    NT_VERIFY(fx.start());
    if (scoped) {
        NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));
        NT_VERIFY(fx.close());
        NT_VERIFY(fx.start());
    } else {
        NT_VERIFY(fx.host->setEnabled(id, true));
    }
    NT_VERIFY(touchFile(fx.stateDir(id) + "/miss-hello"));

    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    const auto detach = nt::makeScopeGuard([&] { player.setMediaResolver(nullptr); });
    const auto routing = fx.host->serviceRoutingChanged.connectScoped([&](const auto &) {
        player.serviceRoutingChanged();
    });
    player.resetQueue({makeExtTrack(id, "one")}, 0);
    if (pauseDuringRetry) player.playAt(0);
    else player.restoreServicePaused(0, 42523);
    NT_VERIFY(nt::waitFor([&] {
        const auto st = fx.status(id);
        return st && st->state == ExtensionStatus::State::Stopped && st->lastError == "extension_hello_timeout"
            && !fx.host->hasForegroundMediaResolve(id);
    }, 8500));
    NT_VERIFY(player.hasPendingServiceResolution());
    NT_VERIFY(backend->playUrls.empty());
    if (pauseDuringRetry) player.pause();
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Paused; }, 5000));
    NT_COMPARE(backend->position(), pauseDuringRetry ? 0 : 42523);
    NT_COMPARE(backend->playUrls.size(), std::size_t{1});
    NT_COMPARE(fx.status(id)->lastError, std::string("extension_hello_timeout"));
    player.stop();
}

void ExtensionLeasesReportingTest::coldStartScopedWaitsForSecrets()
{
    const std::string secretsExe = secretsFixturePath();
    NT_VERIFY2(isExecutableFile(secretsExe), secretsExe.c_str());

    // Part A: Extension-owned readiness in the offline secrets fixture (ExtensionProcess direct):
    // holds incoming connection-scoped requests while post-open secrets.get is in flight,
    // honours cancel and deadline_ms, flushes on success, and never dispatches canceled or
    // expired held requests after secrets.get completes.
    {
        nt::TempDir procDir;
        NT_VERIFY(procDir.isValid());
        const std::string statePath = (procDir.path() / "state").string();
        const std::string traceFile = (fs::path(statePath) / ("trace.jsonl")).string();
        ExtensionManifest manifest;
        manifest.valid = true;
        manifest.protocolVersions = muzaiten::native::Json::array({1});
        manifest.status.id = "example.secretsdirect";
        manifest.status.version = "1.0";
        manifest.status.executable = secretsExe;
        manifest.arguments = {manifest.status.id, manifest.status.version,
                              "--bootstrap-slot", "credential", "--trace", "trace.jsonl"};
        manifest.status.capabilities = {"connections", "actions", "media.resolve"};
        manifest.status.availableOptional = {"secrets"};
        manifest.status.granted = {"connections", "actions", "media.resolve", "secrets"};
        manifest.secretSlots = {"credential"};

        ExtensionProcess process(manifest, (procDir.path() / "data").string(),
                                 statePath, (procDir.path() / "cache").string());
        const nj::Json boundRef{{"connection", "00112233445566778899aabbccddeeff"}, {"generation", 1}};
        ExtensionProcess::IncomingReply heldSecretReply;
        bool openReplied = false;
        process.requested = [&](std::string method, muzaiten::native::Json, std::shared_ptr<ExtensionProcess::Incoming>,
                                ExtensionProcess::IncomingReply reply) {
            if (method == "connections.open") {
                openReplied = true;
                reply((boundRef), {});
            } else if (method == "secrets.get") {
                heldSecretReply = std::move(reply);
            } else {
                reply(muzaiten::native::Json::object(), "unknown_method");
            }
        };
        NT_VERIFY(process.start());
        NT_VERIFY(nt::waitFor([&] { return openReplied && static_cast<bool>(heldSecretReply); }, 5000));

        // While post-open secrets.get is held, send three connection-scoped requests:
        // 1) canceled via cancel message, 2) expires on its own deadline_ms, 3) succeeds once secrets.get replies.
        std::optional<Async::Result<muzaiten::native::Json>> canceledReply, expiredReply, okReply;
        nj::Json cancelActionParams = boundRef;
        cancelActionParams["action"] = "fixture";
        cancelActionParams["input"] = nj::Json{{"op", "use-secret"}, {"expect", "first"},
                                                         {"tag", "canceled-req"}};

        nj::Json okActionParams = boundRef;
        okActionParams["action"] = "fixture";
        okActionParams["input"] = nj::Json{{"op", "use-secret"}, {"expect", "first"},
                                                     {"tag", "ok-req"}};

        nj::Json mediaParams = boundRef;
        mediaParams["item"] = "track-exp";
        mediaParams["purpose"] = "play";

        process.request(101, "actions.invoke", (cancelActionParams), 4000, [&](auto r) { canceledReply = std::move(r); });
        process.request(102, "media.resolve", (mediaParams), 120, [&](auto r) { expiredReply = std::move(r); });
        process.request(103, "actions.invoke", (okActionParams), 4000, [&](auto r) { okReply = std::move(r); });

        // Confirm all three requests entered the fixture's hold queue before canceling.
        NT_VERIFY(nt::waitFor([&] {
            int heldCount = 0;
            for (const auto &ev : readJsonl(traceFile)) {
                if (nj::getString(ev, "event") == "held") ++heldCount;
            }
            return heldCount == 3;
        }, 5000));

        process.cancel(101);
        NT_VERIFY(nt::waitFor([&] { return canceledReply.has_value(); }, 5000));
        NT_COMPARE(canceledReply->status, Async::Status::Canceled);
        NT_COMPARE(canceledReply->error.code, std::string("canceled"));

        NT_VERIFY(nt::waitFor([&] { return expiredReply.has_value(); }, 5000));
        NT_COMPARE(expiredReply->status, Async::Status::Failed);
        NT_COMPARE(expiredReply->error.code, "timeout");
        NT_VERIFY(!okReply.has_value());

        // Deliver the loaded credential; only the surviving held request may be dispatched.
        nj::Json secretResult = boundRef;
        secretResult["value"] = std::string("\xef\xbb\xbf synthetic-credential-fixture-first") + '\0' + " \xf0\x9f\x99\x82 ";
        heldSecretReply((secretResult), {});
        NT_VERIFY(nt::waitFor([&] { return okReply.has_value(); }, 5000));
        NT_VERIFY2(okReply->ok(), okReply->error.code.c_str());
        NT_COMPARE(nj::getString(*okReply->value, "text"), "loaded");

        process.stop();
        NT_VERIFY(nt::waitFor([&] { return !process.running(); }, 5000));

        // Assert from fixture trace that neither the canceled action nor the expired resolve was
        // dispatched after secrets.get replied, and only ok-req ran.
        const auto traceEvents = readJsonl(traceFile);
        bool sawHeldCancel = false;
        int mediaDispatches = 0;
        std::vector<std::string> dispatchedActionTags;
        for (const auto &ev : traceEvents) {
            const std::string kind = nj::getString(ev, "event");
            if (kind == "held_canceled" && nj::getString(ev, "tag") == "canceled-req")
                sawHeldCancel = true;
            else if (kind == "media.resolve")
                ++mediaDispatches;
            else if (kind == "actions.invoke")
                dispatchedActionTags.push_back(nj::getString(ev, "tag"));
        }
        NT_VERIFY(sawHeldCancel);
        NT_COMPARE(mediaDispatches, 0);
        NT_COMPARE(dispatchedActionTags, std::vector<std::string>{"ok-req"});
    }

    // Part A2: Raw JSONL exchange with the fixture without sending any host cancel on the timed-out
    // request, proving the fixture enforces deadline_ms itself and drops both canceled and expired
    // held requests rather than executing them after secrets.get replies.
    {
        nt::TempDir rawDir;
        NT_VERIFY(rawDir.isValid());
        const std::string statePath = (rawDir.path() / "state").string();
        const std::string dataPath = (rawDir.path() / "data").string();
        const std::string traceFile = (fs::path(statePath) / ("direct-trace.jsonl")).string();
        std::error_code mkEc;
        fs::create_directories(statePath, mkEc);
        NT_VERIFY(!mkEc);
        fs::create_directories(dataPath, mkEc);
        NT_VERIFY(!mkEc);

        nt::AsyncProcess proc;
        NT_VERIFY(proc.start(secretsExe,
            {"example.secretsraw", "1.0", "--bootstrap-slot", "credential", "--trace", "direct-trace.jsonl"},
            {{"MUZAITEN_EXTENSION_STATE_DIR", statePath}, {"MUZAITEN_EXTENSION_DATA_DIR", dataPath}}));
        NT_VERIFY(proc.waitForStarted(5000));

        std::string stdoutBuf;
        std::vector<nj::Json> messages;
        auto pumpStdout = [&] {
            stdoutBuf += proc.readAllStandardOutput();
            std::size_t nl = std::string::npos;
            while ((nl = stdoutBuf.find('\n')) != std::string::npos) {
                const std::string line = trimAscii(std::string_view(stdoutBuf).substr(0, nl));
                stdoutBuf.erase(0, nl + 1);
                if (!line.empty()) messages.push_back(nj::parseJsonObject(line).value_or(nj::Json::object()));
            }
        };
        proc.onReadyReadStdout(pumpStdout);
        auto sendJson = [&](const nj::Json &obj) {
            const std::string line = nj::dumpJson(obj) + '\n';
            NT_VERIFY(proc.write(line));
        };
        auto findMsg = [&](auto pred) -> std::optional<nj::Json> {
            for (const auto &m : messages) {
                if (pred(m)) return m;
            }
            return std::nullopt;
        };

        sendJson({{"v", 1}, {"type", "hello"}, {"protocol_versions", nj::Json::array({1})},
                  {"host", nj::Json{{"name", "muzaiten"}, {"version", "test"}}},
                  {"granted", nj::Json::array({"connections", "actions", "media.resolve", "secrets"})}});
        std::optional<nj::Json> openReq;
        NT_VERIFY(nt::waitFor([&] {
            pumpStdout();
            openReq = findMsg([](const nj::Json &m) {
                return nj::getValue(m, "type") == "request" && nj::getValue(m, "method") == "connections.open";
            });
            return openReq.has_value();
        }, 5000));

        const nj::Json boundRef{{"connection", "00112233445566778899aabbccddeeff"}, {"generation", 1}};
        sendJson({{"v", 1}, {"type", "reply"}, {"id", nj::getValue(*openReq, "id")}, {"result", boundRef}});
        std::optional<nj::Json> secretReq;
        NT_VERIFY(nt::waitFor([&] {
            pumpStdout();
            secretReq = findMsg([](const nj::Json &m) {
                return nj::getValue(m, "type") == "request" && nj::getValue(m, "method") == "secrets.get";
            });
            return secretReq.has_value();
        }, 5000));

        // Send three held requests; cancel id=1, let id=2 expire on deadline_ms with NO host cancel.
        nj::Json cancelParams = boundRef;
        cancelParams["action"] = "fixture";
        cancelParams["input"] = nj::Json{{"op", "use-secret"}, {"expect", "first"},
                                                   {"tag", "direct-cancel"}};
        nj::Json expParams = boundRef;
        expParams["item"] = "direct-exp";
        expParams["purpose"] = "play";
        nj::Json okParams = boundRef;
        okParams["action"] = "fixture";
        okParams["input"] = nj::Json{{"op", "use-secret"}, {"expect", "first"},
                                               {"tag", "direct-ok"}};
        sendJson({{"v", 1}, {"type", "request"}, {"id", 1},
                  {"method", "actions.invoke"}, {"params", cancelParams}, {"deadline_ms", 4000}});
        sendJson({{"v", 1}, {"type", "request"}, {"id", 2},
                  {"method", "media.resolve"}, {"params", expParams}, {"deadline_ms", 80}});
        sendJson({{"v", 1}, {"type", "request"}, {"id", 3},
                  {"method", "actions.invoke"}, {"params", okParams}, {"deadline_ms", 4000}});

        NT_VERIFY(nt::waitFor([&] {
            int heldCount = 0;
            for (const auto &ev : readJsonl(traceFile)) {
                if (nj::getString(ev, "event") == "held") ++heldCount;
            }
            return heldCount == 3;
        }, 5000));

        sendJson({{"v", 1}, {"type", "cancel"}, {"id", 1}});
        std::optional<nj::Json> r1, r2, r3;
        NT_VERIFY(nt::waitFor([&] {
            pumpStdout();
            r1 = findMsg([](const nj::Json &m) { return nj::getValue(m, "type") == "reply" && nj::getValue(m, "id") == 1; });
            r2 = findMsg([](const nj::Json &m) { return nj::getValue(m, "type") == "reply" && nj::getValue(m, "id") == 2; });
            return r1.has_value() && r2.has_value();
        }, 5000));
        NT_COMPARE(nj::getString(nj::getObjectOrEmpty(*r1, "error"), "code"), "canceled");
        NT_COMPARE(nj::getString(nj::getObjectOrEmpty(*r2, "error"), "code"), "timeout");
        NT_VERIFY(!findMsg([](const nj::Json &m) { return nj::getValue(m, "type") == "reply" && nj::getValue(m, "id") == 3; }).has_value());

        nj::Json secretResult = boundRef;
        secretResult["value"] = std::string("\xef\xbb\xbf synthetic-credential-fixture-first") + '\0' + " \xf0\x9f\x99\x82 ";
        sendJson({{"v", 1}, {"type", "reply"}, {"id", nj::getValue(*secretReq, "id")}, {"result", secretResult}});
        NT_VERIFY(nt::waitFor([&] {
            pumpStdout();
            r3 = findMsg([](const nj::Json &m) { return nj::getValue(m, "type") == "reply" && nj::getValue(m, "id") == 3; });
            return r3.has_value();
        }, 5000));
        NT_COMPARE(nj::getString(nj::getObjectOrEmpty(*r3, "result"), "text"), "loaded");

        proc.closeWriteChannel();
        NT_VERIFY(proc.waitForFinished(5000));

        const auto directTrace = readJsonl(traceFile);
        bool sawCancel = false, sawTimeout = false;
        int mediaDispatches = 0;
        std::vector<std::string> dispatchedTags;
        for (const auto &ev : directTrace) {
            const std::string kind = nj::getString(ev, "event");
            if (kind == "held_canceled" && nj::getString(ev, "tag") == "direct-cancel") sawCancel = true;
            else if (kind == "held_timeout" && nj::getString(ev, "item") == "direct-exp") sawTimeout = true;
            else if (kind == "media.resolve") ++mediaDispatches;
            else if (kind == "actions.invoke") dispatchedTags.push_back(nj::getString(ev, "tag"));
        }
        NT_VERIFY(sawCancel);
        NT_VERIFY(sawTimeout);
        NT_COMPARE(mediaDispatches, 0);
        NT_COMPARE(dispatchedTags, std::vector<std::string>{"direct-ok"});
    }

    // Part B: End-to-end ExtensionHost with the real offline secrets fixture (which publishes NO status
    // notifications): host flushes queued media.resolve and actions.invoke immediately on connections.open
    // reply; the fixture holds both until post-open secrets.get finishes and fails them at once on error.
    {
        const std::string id = "example.coldsecrets";
        HostFixture fx;
        NT_VERIFY(fx.dir.isValid());

        nj::Json manifest{
            {"manifest_version", 1}, {"id", id}, {"name", "Cold Secrets Fixture"},
            {"version", "1.0"}, {"executable", secretsExe},
            {"args", nj::Json::array({id, "1.0", "--bootstrap-slot", "credential", "--trace", "trace.jsonl"})},
            {"protocol_versions", nj::Json::array({1})},
            {"capabilities", nj::Json::array({"connections", "actions", "media.resolve"})},
            {"optional_capabilities", nj::Json::array({"secrets"})},
            {"secret_slots", nj::Json::array({"credential"})},
            {"actions", nj::Json::array({nj::Json{
                {"id", "fixture"}, {"label", "Fixture"},
                {"placement", "extensions-menu"}, {"input", "text"},
            }})},
        };
        NT_VERIFY(nt::writeFile((fs::path(fx.paths.manifestDirs.front()) / (id + ".extension.json")).string(), nj::dumpJson(manifest)));

        const std::string idStd = id;
        NT_VERIFY(fx.start());
        NT_VERIFY(fx.host->selectSecretBackend(ExtensionSecretBackend::SessionMemory));
        NT_VERIFY(fx.host->setEnabled(idStd, true, false, {"secrets"}));
        NT_VERIFY(nj::getBool(
            fx.host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", idStd}}), "ok"));
        NT_VERIFY(nt::waitFor([&] { return fx.activeConnection(id).has_value(); }, 5000));

        // Launch 1: store a credential in SessionMemory so launch 2 loads it via post-open secrets.get.
        std::optional<Async::Result<ActionResult>> putReply;
        fx.host->invokeAction(idStd, "fixture", muzaiten::native::Json{{"op", "put"}, {"expect", "first"}},
            [&](auto r) { putReply = std::move(r); });
        NT_VERIFY(nt::waitFor([&] { return putReply.has_value(); }, 5000));
        NT_VERIFY(putReply->ok());
        NT_COMPARE(putReply->value->message, std::string("ok"));

        // Stop cleanly while retaining saved connection and SessionMemory secret.
        NT_VERIFY(fx.host->setEnabled(idStd, false));
        NT_VERIFY(fx.host->setEnabled(idStd, true, false, {"secrets"}));
        NT_VERIFY(!fx.activeConnection(id).has_value());

        // Launch 2: cold-start media.resolve AND actions.invoke both queue across connections.open,
        // flush without any status notification, are held by the fixture during secrets.get, and succeed.
        Track track = makeExtTrack(id, "track-cold", "Cold Track");
        std::optional<Async::Result<PlayableSource>> resolved;
        std::optional<Async::Result<ActionResult>> actionRes;
        fx.host->resolver().resolve(track, ResolvePurpose::Play, QualityPolicy{},
            [&](auto r) { resolved = std::move(r); });
        fx.host->invokeAction(idStd, "fixture", muzaiten::native::Json{{"op", "use-secret"}, {"expect", "first"}},
            [&](auto r) { actionRes = std::move(r); });
        NT_VERIFY(nt::waitFor([&] { return resolved.has_value() && actionRes.has_value(); }, 5000));
        NT_VERIFY2(resolved->ok(), (resolved->error.code + ": " + resolved->error.message).c_str());
        NT_VERIFY2(actionRes->ok(), (actionRes->error.code + ": " + actionRes->error.message).c_str());
        NT_COMPARE(actionRes->value->message, std::string("loaded"));

        // Verify trace shows secrets.get succeeded before both requests ran, with zero status barrier.
        const auto lines = readJsonl((fs::path(fx.stateDir(id)) / ("trace.jsonl")).string());
        int openPos = -1, getPos = -1, resolvePos = -1, actionPos = -1;
        for (std::size_t i = 0; i < lines.size(); ++i) {
            const auto &obj = lines.at(i);
            if (nj::getInt(obj, "launch") != 2) continue;
            const std::string ev = nj::getString(obj, "event");
            if (ev == "connections.open") openPos = static_cast<int>(i);
            else if (ev == "secrets.get") { NT_VERIFY(nj::getBool(obj, "ok")); getPos = static_cast<int>(i); }
            else if (ev == "media.resolve") { NT_VERIFY(nj::getBool(obj, "secrets_loaded")); resolvePos = static_cast<int>(i); }
            else if (ev == "actions.invoke") { NT_VERIFY(nj::getBool(obj, "secrets_loaded")); actionPos = static_cast<int>(i); }
        }
        NT_VERIFY(openPos >= 0 && getPos > openPos && resolvePos > getPos && actionPos > getPos);

        // Launch 3: delete the saved secret, cold-start again -> held requests fail at once with needs_sign_in.
        std::optional<Async::Result<ActionResult>> delReply;
        fx.host->invokeAction(idStd, "fixture", muzaiten::native::Json{{"op", "delete"}}, [&](auto r) { delReply = std::move(r); });
        NT_VERIFY(nt::waitFor([&] { return delReply.has_value(); }, 5000));
        NT_VERIFY(delReply->ok());

        NT_VERIFY(fx.host->setEnabled(idStd, false));
        NT_VERIFY(fx.host->setEnabled(idStd, true, false, {"secrets"}));
        resolved.reset();
        actionRes.reset();
        fx.host->resolver().resolve(track, ResolvePurpose::Play, QualityPolicy{},
            [&](auto r) { resolved = std::move(r); });
        fx.host->invokeAction(idStd, "fixture", muzaiten::native::Json{{"op", "use-secret"}, {"expect", "first"}},
            [&](auto r) { actionRes = std::move(r); });
        NT_VERIFY(nt::waitFor([&] { return resolved.has_value() && actionRes.has_value(); }, 5000));
        NT_VERIFY(!resolved->ok());
        NT_COMPARE(resolved->error.code, std::string("needs_sign_in"));
        NT_VERIFY(!actionRes->ok());
        NT_COMPARE(actionRes->error.code, std::string("needs_sign_in"));

        // Launch 4: Keyring backend with no Secret Service on private D-Bus -> fails at once with storage_unavailable.
        NT_VERIFY(fx.host->selectSecretBackend(ExtensionSecretBackend::Keyring));
        NT_VERIFY(fx.host->setEnabled(idStd, false));
        NT_VERIFY(fx.host->setEnabled(idStd, true, false, {"secrets"}));
        resolved.reset();
        actionRes.reset();
        fx.host->resolver().resolve(track, ResolvePurpose::Play, QualityPolicy{},
            [&](auto r) { resolved = std::move(r); });
        fx.host->invokeAction(idStd, "fixture", muzaiten::native::Json{{"op", "use-secret"}, {"expect", "first"}},
            [&](auto r) { actionRes = std::move(r); });
        NT_VERIFY(nt::waitFor([&] { return resolved.has_value() && actionRes.has_value(); }, 5000));
        NT_VERIFY(!resolved->ok());
        NT_COMPARE(resolved->error.code, std::string("storage_unavailable"));
        NT_VERIFY(!actionRes->ok());
        NT_COMPARE(actionRes->error.code, std::string("storage_unavailable"));
        NT_VERIFY(fx.close());
    }

    // Part C: Every connection-scoped method (including actions.invoke) queues during cold start when a saved
    // connection exists, and flushes on connections.open reply without any status notification or secrets grant.
    {
        const std::string id = "example.scopedall";
        HostFixture fx;
        NT_VERIFY(fx.dir.isValid());

        nt::TestTcpServer gate;
        NT_VERIFY(gate.listen(0));
        std::unique_ptr<nt::TestSocket> client;
        gate.onNewConnection([&] {
            client = gate.nextPendingConnection();
        });

        const std::string exe = fx.filePath("bin/scoped_all.py");
        const std::string script = R"PY(#!/usr/bin/env python3
import json, os, socket, sys, wave
from pathlib import Path

port = int(sys.argv[1])
state_dir = Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"])
data_dir = Path(os.environ["MUZAITEN_EXTENSION_DATA_DIR"])
state_dir.mkdir(parents=True, exist_ok=True)
data_dir.mkdir(parents=True, exist_ok=True)
wav_path = data_dir / "tone.wav"
if not wav_path.exists():
    with wave.open(str(wav_path), "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(8000); w.writeframes(b"\0\0" * 400)

log_path = state_dir / "requests.jsonl"
launch_path = state_dir / "launch"
launch = int(launch_path.read_text().strip()) + 1 if launch_path.exists() else 1
launch_path.write_text(str(launch))

def emit(msg):
    sys.stdout.write(json.dumps({"v": 1, **msg}, separators=(",", ":")) + "\n")
    sys.stdout.flush()

binding = {}
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.scopedall", "version": "1.0"},
              "capabilities": msg["granted"]})
        if launch >= 2:
            sock = socket.create_connection(("127.0.0.1", port), timeout=5)
            sock.makefile("r").readline()
            sock.close()
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": "acct-1", "name": "Synthetic"}, "deadline_ms": 4000})
    elif t == "reply" and msg.get("id") == 1:
        binding = msg.get("result", {})
    elif t == "request":
        method = msg["method"]
        params = msg.get("params", {})
        with log_path.open("a", encoding="utf-8") as fh:
            fh.write(json.dumps({"launch": launch, "method": method, "bound": bool(binding),
                                 "has_scope": ("connection" in params and "generation" in params)}) + "\n")
        if method == "actions.invoke":
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "kind": "message", "text": "ok"}})
        elif method == "media.resolve":
            emit({"type": "reply", "id": msg["id"],
                  "result": {**binding,
                             "handle": {"url": wav_path.as_uri(), "expires_at_ms": 4102444800000,
                                        "report_context": {},
                                        "format": {"codec": "pcm", "sample_rate_hz": 8000, "bit_depth": 16, "channels": 1}}}})
        elif method == "playlists.list":
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "playlists": [], "next": None}})
        elif method == "playlists.read":
            emit({"type": "reply", "id": msg["id"],
                  "result": {**binding, "playlist_id": "pl-1", "title": "PL", "revision": "r1",
                             "editable": True, "items": [], "next": None}})
        elif method == "playlists.apply_diff":
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "playlist_id": "pl-1", "revision": "r2"}})
        elif method == "track.feedback":
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "item": "t1", "feedback": "like"}})
        elif method in ("radio.start", "radio.next", "radio.tune"):
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "session_id": "s1", "title": "R", "tracks": []}})
        elif method == "accounts.list":
            emit({"type": "reply", "id": msg["id"],
                  "result": {**binding, "accounts": [{"id": "a1", "label": "Primary", "active": True}]}})
        elif method == "accounts.switch":
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "account_label": "Primary"}})
        else:
            emit({"type": "reply", "id": msg["id"], "error": {"code": "unknown_method"}})
)PY";
        NT_VERIFY(nt::writeFile(exe, script));
        NT_VERIFY(::chmod(exe.c_str(), 0700) == 0);

        nj::Json manifest{
            {"manifest_version", 1}, {"id", id}, {"name", "Scoped All Fixture"},
            {"version", "1.0"}, {"executable", exe},
            {"args", nj::Json::array({std::to_string(gate.serverPort())})},
            {"protocol_versions", nj::Json::array({1})},
            {"capabilities", nj::Json::array({"connections", "actions", "media.resolve", "playlists.write", "radio"})},
            {"actions", nj::Json::array({nj::Json{
                {"id", "ping"}, {"label", "Ping"},
                {"placement", "extensions-menu"}, {"input", "none"},
            }})},
        };
        NT_VERIFY(nt::writeFile((fs::path(fx.paths.manifestDirs.front()) / (id + ".extension.json")).string(), nj::dumpJson(manifest)));

        const std::string idStd = id;
        NT_VERIFY(fx.start());
        NT_VERIFY(fx.host->setEnabled(idStd, true));
        NT_VERIFY(nj::getBool(
            fx.host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", idStd}}), "ok"));
        NT_VERIFY(nt::waitFor([&] { return fx.activeConnection(id).has_value(); }, 5000));

        // Stop cleanly while keeping saved connection; on launch 2, helper pauses before connections.open.
        NT_VERIFY(fx.host->setEnabled(idStd, false));
        NT_VERIFY(fx.host->setEnabled(idStd, true));
        NT_VERIFY(!fx.activeConnection(id).has_value());

        int okCount = 0;
        int doneCount = 0;
        auto finish = [&](bool ok) { ++doneCount; if (ok) ++okCount; };

        fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { finish(r.ok()); });
        fx.host->resolver().resolve(makeExtTrack(id, "t1", "T1"), ResolvePurpose::Play, QualityPolicy{},
            [&](auto r) { finish(r.ok()); });
        fx.host->listExtensionPlaylists(idStd, {}, [&](auto r) { finish(r.ok()); });
        fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { finish(r.ok()); });
        fx.host->applyExtensionPlaylistDiff(idStd, "pl-1", "r1", {}, [&](auto r) { finish(r.ok()); });
        fx.host->sendTrackFeedback(idStd, "t1", "like", [&](auto r) { finish(r.ok()); });
        ExtensionRadioSeed seed;
        seed.kind = "item";
        seed.id = "t1";
        fx.host->startExtensionRadio(idStd, seed, {}, [&](auto r) { finish(r.ok()); });
        const std::string pin = fx.host->serviceRouting()->extension(idStd)->activeConnectionId;
        fx.host->nextExtensionRadio(idStd, "s1", "c1", [&](auto r) { finish(r.ok()); }, pin);
        fx.host->tuneExtensionRadio(idStd, "s1", "chill", [&](auto r) { finish(r.ok()); }, pin);
        fx.host->listAccounts(idStd, [&](auto r) { finish(r.ok()); });
        fx.host->switchAccount(idStd, "a1", "Primary", {}, [&](auto r) { finish(r.ok()); });

        // Helper has completed hello and paused before connections.open; ZERO requests may have arrived yet.
        NT_VERIFY(nt::waitFor([&] { return client != nullptr; }, 5000));
        NT_COMPARE(doneCount, 0);
        NT_VERIFY(readJsonl((fs::path(fx.stateDir(id)) / ("requests.jsonl")).string()).empty());

        // Release connections.open; all 11 connection-scoped methods flush with connection + generation.
        client->write("open\n");
        client->flush();
        NT_VERIFY(nt::waitFor([&] { return doneCount == 11; }, 5000));
        NT_COMPARE(okCount, 11);

        const auto seen = readJsonl((fs::path(fx.stateDir(id)) / ("requests.jsonl")).string());
        NT_COMPARE(seen.size(), 11);
        for (const auto &row : seen) {
            NT_VERIFY2(nj::getBool(row, "bound"), (nj::getString(row, "method")).c_str());
            NT_VERIFY2(nj::getBool(row, "has_scope"), (nj::getString(row, "method")).c_str());
        }
        NT_VERIFY(fx.close());
    }
}

void ExtensionLeasesReportingTest::coldStartQueuedRequestsKeepDeadlines()
{
    const std::string id = "example.colddeadlines";

    nt::TestTcpServer gate;
    NT_VERIFY(gate.listen(0));
    std::unique_ptr<nt::TestSocket> client;
    int gateConnections = 0;
    gate.onNewConnection([&] {
        client = gate.nextPendingConnection();
        ++gateConnections;
    });

    HostFixture fx;
    NT_VERIFY(fx.dir.isValid());
    std::int64_t fakeNowMs = 1'000'000;
    fx.timing.maintenanceMs = 10;
    fx.timing.monotonicClock = [&] { return fakeNowMs; };

    const std::string exe = fx.filePath("bin/cold_deadlines.py");
    const std::string script = R"PY(#!/usr/bin/env python3
import json, os, socket, sys, wave
from pathlib import Path

port = int(sys.argv[1])
version = sys.argv[2] if len(sys.argv) > 2 else "1.0"
state_dir = Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"])
data_dir = Path(os.environ["MUZAITEN_EXTENSION_DATA_DIR"])
state_dir.mkdir(parents=True, exist_ok=True)
data_dir.mkdir(parents=True, exist_ok=True)
wav_path = data_dir / "tone.wav"
if not wav_path.exists():
    with wave.open(str(wav_path), "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(8000); w.writeframes(b"\0\0" * 400)

dl_path = state_dir / "deadlines.jsonl"
launch_path = state_dir / "launch"
launch = int(launch_path.read_text().strip()) + 1 if launch_path.exists() else 1
launch_path.write_text(str(launch))

def emit(msg):
    sys.stdout.write(json.dumps({"v": 1, **msg}, separators=(",", ":")) + "\n")
    sys.stdout.flush()

seq = 0
pending = {}
binding = {}
def req(method, params, cb):
    global seq
    seq += 1
    pending[seq] = cb
    emit({"type": "request", "id": seq, "method": method, "params": params, "deadline_ms": 4000})

for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.colddeadlines", "version": version},
              "capabilities": msg["granted"]})
        cmd = "open"
        if launch >= 2:
            sock = socket.create_connection(("127.0.0.1", port), timeout=5)
            cmd = sock.makefile("r").readline().strip()
            sock.close()
        if cmd == "exit":
            sys.exit(0)
        def on_open(reply):
            global binding
            if "result" in reply:
                binding = reply["result"]
        if cmd == "open-wrong":
            req("connections.open", {"account": "acct-other", "name": "Other"}, on_open)
        elif cmd == "open-invalid":
            req("connections.open", {"account": "", "name": "Broken"}, on_open)
        else:
            req("connections.open", {"account": "acct-1", "name": "Synthetic"}, on_open)
    elif t == "reply":
        cb = pending.pop(msg.get("id"), None)
        if cb: cb(msg)
    elif t == "request":
        method = msg.get("method", "")
        with dl_path.open("a", encoding="utf-8") as fh:
            fh.write(json.dumps({"launch": launch, "method": method, "deadline_ms": msg.get("deadline_ms", 0)}) + "\n")
        if method == "playlists.read":
            emit({"type": "reply", "id": msg["id"],
                  "result": {**binding, "playlist_id": "pl-1", "title": "PL", "revision": "r1",
                             "editable": True, "items": [], "next": None}})
        elif method == "accounts.list":
            emit({"type": "reply", "id": msg["id"],
                  "result": {**binding, "accounts": [{"id": "primary", "label": "Primary", "active": True}]}})
        elif method == "actions.invoke":
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "kind": "message", "text": "ok"}})
        elif method == "media.resolve":
            emit({"type": "reply", "id": msg["id"],
                  "result": {**binding,
                             "handle": {"url": wav_path.as_uri(), "expires_at_ms": 4102444800000,
                                        "report_context": {},
                                        "format": {"codec": "pcm", "sample_rate_hz": 8000, "bit_depth": 16, "channels": 1}}}})
        else:
            emit({"type": "reply", "id": msg["id"], "error": {"code": "unknown_method"}})
)PY";
    NT_VERIFY(nt::writeFile(exe, script));
    NT_VERIFY(::chmod(exe.c_str(), 0700) == 0);

    nj::Json manifest{
        {"manifest_version", 1}, {"id", id}, {"name", "Cold Deadlines Fixture"},
        {"version", "1.0"}, {"executable", exe},
        {"args", nj::Json::array({std::to_string(gate.serverPort()), "1.0"})},
        {"protocol_versions", nj::Json::array({1})},
        {"capabilities", nj::Json::array({"connections", "actions", "media.resolve", "playlists.write"})},
        {"optional_capabilities", nj::Json::array({"radio"})},
        {"actions", nj::Json::array({nj::Json{
            {"id", "ping"}, {"label", "Ping"},
            {"placement", "extensions-menu"}, {"input", "none"},
        }})},
    };
    const std::string manifestPath = (fs::path(fx.paths.manifestDirs.front()) / (id + ".extension.json")).string();
    auto writeManifest = [&](const nj::Json &obj) {
        NT_VERIFY(nt::writeFile(manifestPath, nj::dumpJson(obj)));
    };
    writeManifest(manifest);

    const std::string idStd = id;
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.host->setEnabled(idStd, true));
    NT_VERIFY(nj::getBool(
        fx.host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", idStd}}), "ok"));
    NT_VERIFY(nt::waitFor([&] { return fx.activeConnection(id).has_value(); }, 5000));

    auto resetColdStart = [&] {
        client = nullptr;
        NT_VERIFY(fx.host->setEnabled(idStd, false));
        NT_VERIFY(fx.host->setEnabled(idStd, true, false, {}));
        NT_VERIFY(!fx.activeConnection(id).has_value());
    };

    // Part A: Controlled-clock deadline accounting + expiry while still queued.
    // 1) Queue media.resolve (8s deadline) at t=1_000_000.
    // 2) Advance clock by 4s and queue playlists.read (30s), accounts.list (15s), actions.invoke (30s).
    // 3) Advance clock another 4.5s (total 8.5s for media.resolve, 4.5s for the rest):
    //    - media.resolve MUST expire while still queued with "timeout" and NEVER be dispatched.
    //    - Remaining three MUST dispatch with time spent queued deducted (neither clamped to 8s
    //      nor restarted to full 30s/15s budgets).
    resetColdStart();
    std::optional<Async::Result<PlayableSource>> mediaReply;
    std::optional<Async::Result<ExtensionPlaylistDetail>> plReply;
    std::optional<Async::Result<std::vector<ExtensionAccountEntry>>> acctReply;
    std::optional<Async::Result<ActionResult>> actReply;

    fx.host->resolver().resolve(makeExtTrack(id, "t-exp", "Exp"), ResolvePurpose::Play, QualityPolicy{},
        [&](auto r) { mediaReply = std::move(r); });
    NT_VERIFY(nt::waitFor([&] { return client != nullptr; }, 5000));

    fakeNowMs += 4000;
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->listAccounts(idStd, [&](auto r) { acctReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });

    fakeNowMs += 4500;
    NT_VERIFY(nt::waitFor([&] { return mediaReply.has_value(); }, 5000));
    NT_VERIFY(!mediaReply->ok());
    NT_COMPARE(mediaReply->error.code, std::string("timeout"));
    NT_VERIFY(!plReply.has_value() && !acctReply.has_value() && !actReply.has_value());

    client->write("open\n");
    client->flush();
    NT_VERIFY(nt::waitFor([&] { return plReply.has_value() && acctReply.has_value() && actReply.has_value(); }, 5000));
    NT_VERIFY2(plReply->ok(), plReply->error.code.c_str());
    NT_VERIFY2(acctReply->ok(), acctReply->error.code.c_str());
    NT_VERIFY2(actReply->ok(), actReply->error.code.c_str());

    std::unordered_map<std::string, std::int64_t> observed;
    for (const auto &obj : readJsonl((fs::path(fx.stateDir(id)) / ("deadlines.jsonl")).string())) {
        if (nj::getInt(obj, "launch") != 2) continue;
        observed.emplace(nj::getString(obj, "method"), nj::getInt64(obj, "deadline_ms"));
    }
    NT_VERIFY(!observed.contains("media.resolve"));
    const std::int64_t plDl = observed.at("playlists.read");
    const std::int64_t acctDl = observed.at("accounts.list");
    const std::int64_t actDl = observed.at("actions.invoke");
    NT_VERIFY2(plDl > 20000 && plDl <= 26000, ("playlists.read deadline_ms=" + std::to_string(plDl)).c_str());
    NT_VERIFY2(acctDl > 8500 && acctDl <= 11000, ("accounts.list deadline_ms=" + std::to_string(acctDl)).c_str());
    NT_VERIFY2(actDl > 20000 && actDl <= 26000, ("actions.invoke deadline_ms=" + std::to_string(actDl)).c_str());

    // Part B: Failed connections.open (reopen account mismatch -> stale_connection) fails every queued request
    // immediately with stale_connection rather than timeout.
    resetColdStart();
    plReply.reset();
    actReply.reset();
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });
    NT_VERIFY(nt::waitFor([&] { return client != nullptr; }, 5000));
    client->write("open-wrong\n");
    client->flush();
    NT_VERIFY(nt::waitFor([&] { return plReply.has_value() && actReply.has_value(); }, 5000));
    NT_VERIFY(!plReply->ok() && !actReply->ok());
    NT_COMPARE(plReply->error.code, std::string("stale_connection"));
    NT_COMPARE(actReply->error.code, std::string("stale_connection"));

    // Part C: Synchronously rejected connections.open (invalid params -> invalid_connection) fails every queued
    // request immediately with invalid_connection rather than timeout.
    resetColdStart();
    plReply.reset();
    actReply.reset();
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });
    NT_VERIFY(nt::waitFor([&] { return client != nullptr; }, 5000));
    client->write("open-invalid\n");
    client->flush();
    NT_VERIFY(nt::waitFor([&] { return plReply.has_value() && actReply.has_value(); }, 5000));
    NT_VERIFY(!plReply->ok() && !actReply->ok());
    NT_COMPARE(plReply->error.code, std::string("invalid_connection"));
    NT_COMPARE(actReply->error.code, std::string("invalid_connection"));

    // Part D (preservation witness): Process exit before connections.open fails every queued request
    // immediately with extension_unavailable.
    resetColdStart();
    plReply.reset();
    actReply.reset();
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });
    NT_VERIFY(nt::waitFor([&] { return client != nullptr; }, 5000));
    client->write("exit\n");
    client->flush();
    NT_VERIFY(nt::waitFor([&] { return plReply.has_value() && actReply.has_value(); }, 5000));
    NT_VERIFY(!plReply->ok() && !actReply->ok());
    NT_COMPARE(plReply->error.code, std::string("extension_unavailable"));
    NT_COMPARE(actReply->error.code, std::string("extension_unavailable"));

    // Part F: Process replacement via capability reapproval (setEnabled(id, true, false, optionalGrants))
    // while requests are queued before connections.open fails every queued request immediately with
    // extension_unavailable rather than stranding them after generation increments.
    resetColdStart();
    plReply.reset();
    actReply.reset();
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });
    NT_VERIFY(nt::waitFor([&] { return client != nullptr; }, 5000));
    const int preReapproveLaunch = std::atoi(trimAscii(readRawFile((fs::path(fx.stateDir(id)) / ("launch")).string())).c_str());
    NT_VERIFY(fx.host->setEnabled(idStd, true, false, {"radio"}));
    NT_VERIFY(nt::waitFor([&] { return plReply.has_value() && actReply.has_value(); }, 5000));
    NT_VERIFY(!plReply->ok() && !actReply->ok());
    NT_COMPARE(plReply->error.code, std::string("extension_unavailable"));
    NT_COMPARE(actReply->error.code, std::string("extension_unavailable"));
    for (const auto &obj : readJsonl((fs::path(fx.stateDir(id)) / ("deadlines.jsonl")).string())) {
        NT_VERIFY(nj::getInt(obj, "launch") != preReapproveLaunch);
    }

    // Subsequent cold-start request after reapproval succeeds cleanly.
    const int beforeReapproveOpen = gateConnections;
    plReply.reset();
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    NT_VERIFY(nt::waitFor([&] { return gateConnections > beforeReapproveOpen && client != nullptr; }, 5000));
    client->write("open\n");
    client->flush();
    NT_VERIFY(nt::waitFor([&] { return plReply.has_value(); }, 5000));
    NT_VERIFY2(plReply->ok(), plReply->error.code.c_str());

    // Part G: Sibling process replacement via approveUpdate (with session migration) while requests
    // are queued before connections.open fails every queued request immediately with extension_unavailable.
    client = nullptr;
    NT_VERIFY(fx.host->setEnabled(idStd, false));
    NT_VERIFY(fx.host->setEnabled(idStd, true, false, {"radio"}));
    NT_VERIFY(!fx.activeConnection(id).has_value());
    plReply.reset();
    actReply.reset();
    const int beforeUpdateGate = gateConnections;
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });
    NT_VERIFY(nt::waitFor([&] { return gateConnections > beforeUpdateGate && client != nullptr; }, 5000));
    const int preUpdateLaunch = std::atoi(trimAscii(readRawFile((fs::path(fx.stateDir(id)) / ("launch")).string())).c_str());

    nj::Json updatedManifest = manifest;
    updatedManifest["version"] = "1.1";
    updatedManifest["args"] = nj::Json::array({std::to_string(gate.serverPort()), "1.1"});
    writeManifest(updatedManifest);

    std::optional<bool> updateOk;
    std::string updateErr;
    const int beforeMigratedStart = gateConnections;
    fx.host->approveUpdate(idStd, {"radio"}, [&](bool ok, std::string err) {
        updateOk = ok;
        updateErr = std::move(err);
    });
    NT_VERIFY(nt::waitFor([&] { return updateOk.has_value() && plReply.has_value() && actReply.has_value(); }, 5000));
    NT_VERIFY2(*updateOk, updateErr.c_str());
    NT_VERIFY(!plReply->ok() && !actReply->ok());
    NT_COMPARE(plReply->error.code, std::string("extension_unavailable"));
    NT_COMPARE(actReply->error.code, std::string("extension_unavailable"));
    for (const auto &obj : readJsonl((fs::path(fx.stateDir(id)) / ("deadlines.jsonl")).string())) {
        NT_VERIFY(nj::getInt(obj, "launch") != preUpdateLaunch);
    }
    // Let the migrated launch open so the saved connection is ready for Part H.
    NT_VERIFY(nt::waitFor([&] { return gateConnections > beforeMigratedStart && client != nullptr; }, 5000));
    client->write("open\n");
    client->flush();
    NT_VERIFY(nt::waitFor([&] { return fx.activeConnection(id).has_value(); }, 5000));

    // Part H: Removing the saved connection while requests are queued before connections.open fails
    // every queued request immediately with stale_connection and never dispatches them.
    client = nullptr;
    NT_VERIFY(fx.host->setEnabled(idStd, false));
    NT_VERIFY(fx.host->setEnabled(idStd, true, false, {"radio"}));
    NT_VERIFY(!fx.activeConnection(id).has_value());
    std::optional<ExtensionConnectionRef> savedRef;
    for (const auto &c : fx.status(id)->connections) {
        if (!c.retired) { savedRef = c.ref; break; }
    }
    NT_VERIFY(savedRef.has_value());

    plReply.reset();
    actReply.reset();
    const int beforeRemoveGate = gateConnections;
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });
    NT_VERIFY(nt::waitFor([&] { return gateConnections > beforeRemoveGate && client != nullptr; }, 5000));
    const int preRemoveLaunch = std::atoi(trimAscii(readRawFile((fs::path(fx.stateDir(id)) / ("launch")).string())).c_str());

    const auto removeRes = (fx.host->handleIpc("extensions-remove-connection", muzaiten::native::Json{
        {"id", idStd},
        {"connection", savedRef->id},
        {"generation", static_cast<int64_t>(savedRef->generation)},
    }));
    NT_VERIFY2(nj::getBool(removeRes, "ok"), (nj::getString(removeRes, "error")).c_str());
    NT_VERIFY(nt::waitFor([&] { return plReply.has_value() && actReply.has_value(); }, 5000));
    NT_VERIFY(!plReply->ok() && !actReply->ok());
    NT_COMPARE(plReply->error.code, std::string("stale_connection"));
    NT_COMPARE(actReply->error.code, std::string("stale_connection"));
    client->write("open\n");
    client->flush();
    NT_VERIFY(nt::waitFor([&] { return !fx.activeConnection(id).has_value(); }, 5000));
    for (const auto &obj : readJsonl((fs::path(fx.stateDir(id)) / ("deadlines.jsonl")).string())) {
        NT_VERIFY(nj::getInt(obj, "launch") != preRemoveLaunch);
    }

    NT_VERIFY(fx.close());

    // Part E: Request already expired when flushPendingScoped runs (before maintenance tick fires)
    // must fail with "timeout" without ever being dispatched to the helper.
    {
        HostFixture fxFlush;
        NT_VERIFY(fxFlush.dir.isValid());
        std::int64_t flushNowMs = 5'000'000;
        fxFlush.timing.maintenanceMs = 60000;
        fxFlush.timing.monotonicClock = [&] { return flushNowMs; };

        const std::string flushId = "example.coldflush";
        const std::string flushIdStd = flushId;
        const std::string flushExe = fxFlush.filePath("bin/cold_flush.py");
        std::string flushScript = script;
        { const std::string from = "example.colddeadlines", to = "example.coldflush"; for (std::size_t pos = 0; (pos = flushScript.find(from, pos)) != std::string::npos; pos += to.size()) flushScript.replace(pos, from.size(), to); }
        NT_VERIFY(nt::writeFile(flushExe, flushScript));
        NT_VERIFY(::chmod(flushExe.c_str(), 0700) == 0);

        nj::Json fman = manifest;
        fman["id"] = flushId;
        fman["executable"] = flushExe;
        NT_VERIFY(nt::writeFile((fs::path(fxFlush.paths.manifestDirs.front()) / (flushId + ".extension.json")).string(), nj::dumpJson(fman)));

        NT_VERIFY(fxFlush.start());
        NT_VERIFY(fxFlush.host->setEnabled(flushIdStd, true));
        NT_VERIFY(nj::getBool(
            fxFlush.host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", flushIdStd}}), "ok"));
        NT_VERIFY(nt::waitFor([&] { return fxFlush.activeConnection(flushId).has_value(); }, 5000));

        client = nullptr;
        NT_VERIFY(fxFlush.host->setEnabled(flushIdStd, false));
        NT_VERIFY(fxFlush.host->setEnabled(flushIdStd, true));
        NT_VERIFY(!fxFlush.activeConnection(flushId).has_value());

        std::optional<Async::Result<PlayableSource>> staleMedia;
        std::optional<Async::Result<ActionResult>> liveAction;
        fxFlush.host->resolver().resolve(makeExtTrack(flushId, "t-stale", "Stale"), ResolvePurpose::Play,
            QualityPolicy{}, [&](auto r) { staleMedia = std::move(r); });
        NT_VERIFY(nt::waitFor([&] { return client != nullptr; }, 5000));

        flushNowMs += 9000; // Past media.resolve's 8s deadline, while maintenance timer is 60s away.
        fxFlush.host->invokeAction(flushIdStd, "ping", {}, [&](auto r) { liveAction = std::move(r); });
        NT_VERIFY(!staleMedia.has_value());
        client->write("open\n");
        client->flush();
        NT_VERIFY(nt::waitFor([&] { return staleMedia.has_value() && liveAction.has_value(); }, 5000));
        NT_VERIFY(!staleMedia->ok());
        NT_COMPARE(staleMedia->error.code, std::string("timeout"));
        NT_VERIFY2(liveAction->ok(), liveAction->error.code.c_str());

        std::unordered_map<std::string, std::int64_t> flushSeen;
        for (const auto &obj : readJsonl((fs::path(fxFlush.stateDir(flushId)) / ("deadlines.jsonl")).string())) {
            if (nj::getInt(obj, "launch") != 2) continue;
            flushSeen.emplace(nj::getString(obj, "method"), nj::getInt64(obj, "deadline_ms"));
        }
        NT_VERIFY(!flushSeen.contains("media.resolve"));
        NT_VERIFY(flushSeen.contains("actions.invoke"));
        NT_VERIFY(fxFlush.close());
    }
}

void ExtensionLeasesReportingTest::mediaResolveParsesProvisionalArtworkFlag()
{
    Track track = makeExtTrack("example.art", "fixture-song");
    track.queueOccurrenceId = "art-occurrence";
    const auto expiry = currentEpochMs() + 600000;
    const nj::Json handle{{"url", "http://127.0.0.1/stream"},
                             {"expires_at_ms", expiry}, {"report_context", nj::Json::object()}};
    nj::Json replyArtwork;
    ExtensionMediaHooks hooks;
    hooks.request = [&](std::string, std::string, muzaiten::native::Json, auto done, std::uint64_t) {
        done({1, 0, Async::Status::Ok, (nj::Json{{"handle", handle}, {"artwork", replyArtwork}}), {}});
        return 1;
    };
    ExtensionMediaResolver resolver(std::move(hooks));
    const auto resolveOnce = [&] {
        Async::Result<PlayableSource> result;
        resolver.resolve(track, ResolvePurpose::Play, QualityPolicy{}, [&](auto value) { result = std::move(value); });
        return result;
    };

    // 1. Provisional flag true propagates onto MediaArtworkRef.
    replyArtwork = nj::Json{{"ref", "art-hqdefault"}, {"provisional", true}};
    auto result = resolveOnce();
    NT_VERIFY(result.ok());
    NT_COMPARE(result.value->artwork.ref, std::string("art-hqdefault"));
    NT_COMPARE(result.value->artwork.provisional, true);

    // 2. Omitted provisional flag defaults to false.
    replyArtwork = nj::Json{{"ref", "art-real-lh3"}};
    result = resolveOnce();
    NT_VERIFY(result.ok());
    NT_COMPARE(result.value->artwork.ref, "art-real-lh3");
    NT_COMPARE(result.value->artwork.provisional, false);

    // 3. Explicit non-bool provisional value is rejected with invalid_media_handle.
    replyArtwork = nj::Json{{"ref", "art-bad-prov"}, {"provisional", "yes"}};
    result = resolveOnce();
    NT_VERIFY(!result.ok());
    NT_COMPARE(result.error.code, "invalid_media_handle");
}

// Claim: an armed gapless successor delivers a durable `started` event marked
// `prospective: true` with `gapless_from`, persists that marker in the outbox,
// omits `prospective` on non-prospective starts and `ended` events (including
// crash-recovered `ended`), and settles a disarmed successor with
// `ended(replaced)` at zero audible time.
void ExtensionLeasesReportingTest::prospectiveGaplessStartWireMarkerAndSettlement()
{
    const std::string id = "example.prospective";
    const nj::Json capacity{
        {"peak_live_leases", 3},
        {"concurrent_reads", 2},
        {"min_speculative_resolve_interval_ms", 0},
        {"max_prefetch_depth", 1},
    };
    HostFixture fx;
    NT_VERIFY(fx.dir.isValid());
    NT_VERIFY(fx.addE1b(id, {}, {"actions", "media.resolve", "playback.report"},
                      {"connections", "lease"}, "acct-1", capacity));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));

    const std::string eventsPath = (fs::path(fx.stateDir(id)) / ("events.jsonl")).string();
    const auto deliveredData = [&]() -> std::vector<nj::Json> {
        std::vector<nj::Json> out;
        for (const auto &row : readJsonl(eventsPath))
            out.push_back(nj::getObjectOrEmpty(row, "data"));
        return out;
    };
    const auto findEvent = [](const std::vector<nj::Json> &events, const std::string &item, const std::string &kind) -> std::optional<nj::Json> {
        for (const auto &ev : events) {
            if (nj::getString(ev, "item") == item && nj::getString(ev, "kind") == kind)
                return ev;
        }
        return std::nullopt;
    };

    auto *backend = new FakeBackend();
    backend->allowServiceHandoff = true;
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    const auto clearResolver = nt::makeScopeGuard([&] { player.setMediaResolver(nullptr); });
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    player.resetQueue({
        makeExtTrack(id, "item-1", "Track 1"),
        makeExtTrack(id, "item-2", "Track 2"),
        makeExtTrack(id, "item-3", "Track 3"),
    });
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    backend->triggerFirstAudio();

    // 1. Ordinary non-prospective start delivers `started` without `prospective`.
    NT_VERIFY(nt::waitFor([&] { return findEvent(deliveredData(), "item-1", "started").has_value(); }, 5000));
    const nj::Json start1 = *findEvent(deliveredData(), "item-1", "started");
    const std::string session1 = nj::getString(start1, "session");
    NT_VERIFY(!session1.empty());
    NT_VERIFY2(!start1.contains("prospective"), "Non-prospective started event must omit prospective");
    NT_VERIFY(!start1.contains("gapless_from"));

    // 2. Advancing near end of Track 1 arms Track 2 and commits + delivers a prospective start.
    NT_VERIFY(nt::waitFor([&] { return !backend->m_preparedOpeningKey.empty(); }, 5000));
    backend->advancePosition(175000);
    NT_VERIFY(nt::waitFor([&] {
        return backend->m_handoffArmed && findEvent(deliveredData(), "item-2", "started").has_value();
    }, 5000));

    const nj::Json start2 = *findEvent(deliveredData(), "item-2", "started");
    const std::string session2 = nj::getString(start2, "session");
    NT_VERIFY(!session2.empty());
    NT_VERIFY(session2 != session1);
    NT_COMPARE(nj::getString(start2, "gapless_from"), session1);
    NT_VERIFY2(nj::getValue(start2, "prospective").is_boolean() && nj::getBool(start2, "prospective"),
             "Armed gapless successor started event must carry prospective: true");
    NT_COMPARE(nj::getInt64(start2, "audible_ms"), std::int64_t(0));
    NT_COMPARE(nj::getInt64(start2, "position_ms"), std::int64_t(0));

    // Verify persisted outbox payload retains prospective: true across storage.
    const auto persisted = fx.outboxEvents(id);
    const auto persistedStart2 = findEvent(persisted, "item-2", "started");
    NT_VERIFY(persistedStart2.has_value());
    NT_VERIFY(nj::getValue(*persistedStart2, "prospective").is_boolean() && nj::getBool(*persistedStart2, "prospective"));

    // 3. Disarming the armed successor settles it with ended(replaced) and zero audible time.
    player.removeRows({1});
    NT_VERIFY(!backend->m_handoffArmed);
    NT_VERIFY(nt::waitFor([&] {
        return findEvent(deliveredData(), "item-2", "ended").has_value();
    }, 5000));
    const nj::Json end2 = *findEvent(deliveredData(), "item-2", "ended");
    NT_COMPARE(nj::getString(end2, "session"), session2);
    NT_COMPARE(nj::getString(end2, "reason"), "replaced");
    NT_COMPARE(nj::getInt64(end2, "audible_ms"), std::int64_t(0));
    NT_COMPARE(nj::getInt64(end2, "position_ms"), std::int64_t(0));
    NT_VERIFY2(!end2.contains("prospective"), "ended(replaced) must omit prospective");

    // 4. Arming Track 3 and completing the natural gapless handoff ends Track 1 naturally
    //    and confirms Track 3 without emitting a duplicate started event.
    NT_VERIFY(nt::waitFor([&] { return !backend->m_preparedOpeningKey.empty(); }, 5000));
    backend->advancePosition(176000);
    NT_VERIFY(nt::waitFor([&] {
        return backend->m_handoffArmed && findEvent(deliveredData(), "item-3", "started").has_value();
    }, 5000));
    const nj::Json start3 = *findEvent(deliveredData(), "item-3", "started");
    const std::string session3 = nj::getString(start3, "session");
    NT_COMPARE(nj::getString(start3, "gapless_from"), session1);
    NT_VERIFY(nj::getValue(start3, "prospective").is_boolean() && nj::getBool(start3, "prospective"));

    backend->triggerGaplessAdvance();
    NT_VERIFY(nt::waitFor([&] { return findEvent(deliveredData(), "item-1", "ended").has_value(); }, 5000));
    const nj::Json end1 = *findEvent(deliveredData(), "item-1", "ended");
    NT_COMPARE(nj::getString(end1, "session"), session1);
    NT_COMPARE(nj::getString(end1, "reason"), "natural");
    NT_VERIFY(!end1.contains("prospective"));
    NT_COMPARE(player.currentPlaybackSessionId(), session3);

    player.stop();
    NT_VERIFY(nt::waitFor([&] { return findEvent(deliveredData(), "item-3", "ended").has_value(); }, 5000));
    const nj::Json end3 = *findEvent(deliveredData(), "item-3", "ended");
    NT_COMPARE(nj::getString(end3, "session"), session3);
    NT_VERIFY(!end3.contains("prospective"));
    player.setMediaResolver(nullptr);
    NT_VERIFY(fx.close());

    // 5. Restart recovery on an un-ended prospective start preserves prospective: true on the
    //    persisted started row and omits prospective from the synthesized ended(interrupted) row.
    {
        nt::TempDir boxDir;
        NT_VERIFY(boxDir.isValid());
        const std::string dbPath = (boxDir.path() / "outbox.sqlite").string();
        const std::string idStd = id;
        {
            ExtensionOutbox box(dbPath);
            auto initDone = std::make_shared<std::optional<bool>>();
            box.initialize([initDone](bool ok, std::string) { *initDone = ok; });
            NT_VERIFY(nt::waitFor([initDone] { return initDone->has_value() && **initDone; }, 5000));
            auto appDone = std::make_shared<std::optional<bool>>();
            box.append(idStd, start2, [appDone](bool ok, std::string) { *appDone = ok; });
            NT_VERIFY(nt::waitFor([appDone] { return appDone->has_value() && **appDone; }, 5000));
            auto shutDone = std::make_shared<bool>(false);
            box.shutdown([shutDone] { *shutDone = true; });
            NT_VERIFY(nt::waitFor([shutDone] { return *shutDone; }, 5000));
        }
        {
            ExtensionOutbox reopened(dbPath);
            auto initDone = std::make_shared<std::optional<bool>>();
            reopened.initialize([initDone](bool ok, std::string) { *initDone = ok; });
            NT_VERIFY(nt::waitFor([initDone] { return initDone->has_value() && **initDone; }, 5000));
            auto pending = std::make_shared<std::optional<std::vector<ExtensionOutboxEvent>>>();
            reopened.pending(idStd, 0, 16, [pending](std::vector<ExtensionOutboxEvent> rows, std::string err) {
                if (err.empty()) *pending = std::move(rows);
            });
            NT_VERIFY(nt::waitFor([pending] { return pending->has_value(); }, 5000));
            NT_COMPARE(pending->value().size(), std::size_t{2});
            const nj::Json persistedStarted = (pending->value().at(0).data);
            const nj::Json recoveredEnded = (pending->value().at(1).data);
            NT_COMPARE(nj::getString(persistedStarted, "kind"), "started");
            NT_VERIFY(nj::getValue(persistedStarted, "prospective").is_boolean() && nj::getBool(persistedStarted, "prospective"));
            NT_COMPARE(nj::getString(recoveredEnded, "kind"), "ended");
            NT_COMPARE(nj::getString(recoveredEnded, "reason"), "interrupted");
            NT_VERIFY(nj::getBool(recoveredEnded, "recovered"));
            NT_VERIFY2(!recoveredEnded.contains("prospective"), "Recovered ended event must omit prospective");
            auto shutDone = std::make_shared<bool>(false);
            reopened.shutdown([shutDone] { *shutDone = true; });
            NT_VERIFY(nt::waitFor([shutDone] { return *shutDone; }, 5000));
        }
    }
}

void ExtensionLeasesReportingTest::armedPreparedHandleRefreshesBeforeExpiryKeepsGapless()
{
    class HandoffBackend final : public PlaybackBackend {
    public:
        HandoffBackend() = default;
        void setProfile(const PlaybackProfile &) override {}
        void setTimingAttempt(std::uint64_t attempt) override { m_timingAttempt = attempt; }
        void play(const std::string &url) override
        {
            noteTransportRequest();
            m_current = url;
            m_hasSource = !url.empty();
            m_position = 0;
            playUrls.push_back(m_current);
            setState(State::Playing);
            positionChanged(0);
        }
        void loadPaused(const std::string &url) override
        {
            noteTransportRequest();
            m_current = url;
            m_hasSource = !url.empty();
            m_position = 0;
            playUrls.push_back(m_current);
            setState(State::Paused);
        }
        void prepareNext(const std::string &url) override { m_prepared = url; }
        void pause() override { if (m_hasSource) setState(State::Paused); }
        void resume() override { if (m_hasSource) setState(State::Playing); }
        void stop() override
        {
            noteTransportRequest();
            m_hasSource = false;
            m_current.clear();
            m_prepared.clear();
            m_position = 0;
            m_armedGen = 0;
            if (auto cb = std::exchange(m_activeReadFinished, {})) cb();
            discardPreparedServiceOpening();
            setState(State::Stopped);
        }
        void seek(std::int64_t positionMs) override
        {
            noteTransportRequest();
            m_position = std::max<std::int64_t>(0, positionMs);
            positionChanged(m_position);
        }
        void setVolume(double) override {}
        State state() const override { return m_state; }
        bool hasSource() const override { return m_hasSource; }
        std::int64_t position() const override { return m_position; }
        std::int64_t duration() const override { return m_duration; }

        bool canArmServiceHandoff() const override { return m_state == State::Playing && !m_boundaryClosed; }
        bool armServiceHandoff(std::uint64_t generation, std::uint64_t) override
        {
            if (m_armedGen != 0 || !canArmServiceHandoff() || m_preparedOpeningUrl.empty()) return false;
            m_armedGen = generation;
            ++armCalls;
            return true;
        }
        void withdrawServiceHandoff() override
        {
            if (m_armedGen != 0) {
                m_armedGen = 0;
                ++withdrawCalls;
            }
        }
        void prepareServiceOpening(const std::string &url, const ServiceStreamInfo &info, bool) override
        {
            discardPreparedServiceOpening();
            m_preparedOpeningUrl = url;
            m_preparedOpeningKey = info.openingKey;
            m_preparedReadFinished = info.readFinished;
            serviceOpeningReady(info.openingKey);
        }
        bool preparedServiceOpeningUsable(const std::string &url, const std::string &openingKey = {}) const override
        {
            return !m_preparedOpeningUrl.empty() && url == m_preparedOpeningUrl
                && (openingKey.empty() || openingKey == m_preparedOpeningKey);
        }
        void discardPreparedServiceOpening() override
        {
            m_preparedOpeningUrl.clear();
            m_preparedOpeningKey.clear();
            if (auto cb = std::exchange(m_preparedReadFinished, {})) cb();
        }
        void purgeServiceOpenings(const std::string &, const std::string &, const std::string &) override
        {
            discardPreparedServiceOpening();
        }

        void advancePosition(std::int64_t posMs)
        {
            m_position = posMs;
            positionChanged(posMs);
        }
        void triggerFirstAudio() { firstAudioRendered(std::exchange(m_timingAttempt, 0)); }
        void triggerServiceHandoff()
        {
            NT_VERIFY(m_armedGen != 0);
            m_armedGen = 0;
            m_current = m_preparedOpeningUrl;
            m_preparedOpeningUrl.clear();
            m_preparedOpeningKey.clear();
            if (auto cb = std::exchange(m_activeReadFinished, {})) cb();
            m_activeReadFinished = std::exchange(m_preparedReadFinished, {});
            m_position = 0;
            preparedTrackStarted();
        }
        void triggerNaturalEnd()
        {
            m_boundaryClosed = true;
            if (auto cb = std::exchange(m_activeReadFinished, {})) cb();
            finished();
            m_boundaryClosed = false;
        }

        std::vector<std::string> playUrls;
        std::string m_current;
        std::string m_prepared;
        std::string m_preparedOpeningUrl;
        std::string m_preparedOpeningKey;
        std::function<void()> m_preparedReadFinished;
        std::function<void()> m_activeReadFinished;
        State m_state = State::Stopped;
        bool m_hasSource = false;
        bool m_boundaryClosed = false;
        std::int64_t m_position = 0;
        std::int64_t m_duration = 180000;
        std::uint64_t m_timingAttempt = 0;
        std::uint64_t m_armedGen = 0;
        int armCalls = 0;
        int withdrawCalls = 0;

    private:
        void setState(State next)
        {
            if (m_state == next) return;
            m_state = next;
            stateChanged(next);
        }
    };

    class CapacityGuardResolver final : public MediaResolver {
    public:
        struct PendingResolve {
            Async::RequestId id = 0;
            Track track;
            ResolvePurpose purpose = ResolvePurpose::Play;
            Done done;
        };

        Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
        {
            return resolve(track, purpose, QualityPolicy{}, std::move(done));
        }
        Async::RequestId resolve(const Track &track, ResolvePurpose purpose, const QualityPolicy &, Done done,
                                 std::uint64_t = 0) override
        {
            const Async::RequestId id = ++nextReqId;
            const int projected = static_cast<int>(liveLeases.size() + pending.size() + 1);
            maxProjectedLeases = std::max(maxProjectedLeases, projected);
            resolvePurposes.push_back({track.queueOccurrenceId, purpose});
            pending.push_back({id, track, purpose, std::move(done)});
            return id;
        }
        void cancel(Async::RequestId request) override
        {
            pending.erase(std::remove_if(pending.begin(), pending.end(),
                                         [request](const PendingResolve &p) { return p.id == request; }),
                          pending.end());
        }
        bool requiresPlaybackAdmission(const Track &) const override { return true; }
        void admitPlayback(const PlaybackSessionEvent &event, AdmissionDone done) override
        {
            admittedEvents.push_back(event);
            done(true, {});
        }
        bool sourceIsCurrent(const PlayableSource &source) const override
        {
            return !source.lease.valid() || liveLeases.contains(source.lease.leaseId);
        }
        bool promoteSource(PlayableSource &source) override
        {
            if (!sourceIsCurrent(source)) return false;
            source.lease.speculative = false;
            const std::string leaseQ = source.lease.leaseId;
            if (source.lease.valid()) {
                liveLeases[leaseQ].speculative = false;
            }
            for (auto it = liveReads.begin(); it != liveReads.end(); ++it) {
                if (it->second.leaseId == leaseQ) it->second.speculative = false;
            }
            return true;
        }
        void releaseLease(const MediaLease &lease) override
        {
            if (!lease.valid()) return;
            const std::string leaseQ = lease.leaseId;
            releasedLeases.push_back(leaseQ);
            liveLeases.erase(leaseQ);
        }
        std::optional<std::uint64_t> beginRead(const PlayableSource &source, bool speculative) override
        {
            if (speculative) {
                if (static_cast<int>(liveReads.size()) >= concurrentReads) return std::nullopt;
                const int specCount = static_cast<int>(std::ranges::count_if(liveReads, [](const auto &kv) { return kv.second.speculative; }));
                if (specCount >= concurrentReads - 1) return std::nullopt;
            }
            const std::uint64_t token = ++nextReadToken;
            liveReads[token] = {source.lease.leaseId, speculative};
            maxConcurrentReads = std::max<int>(maxConcurrentReads, static_cast<int>(liveReads.size()));
            return token;
        }
        void endRead(const std::string &, std::uint64_t reservation) override
        {
            liveReads.erase(reservation);
        }

        std::string completeNext(const std::string &url, std::int64_t expiresAtMs, const std::string &streamTag = {})
        {
            assert(!pending.empty());
            auto req = std::move(pending.front());
            pending.erase(pending.begin());
            const std::string leaseId = "lease-" + std::to_string(++nextLeaseNum);
            PlayableSource src;
            src.url = url;
            src.expiresAtMs = expiresAtMs;
            src.local = false;
            src.extensionId = "example.refresh";
            src.connectionId = "conn-1";
            src.connectionGeneration = 1;
            src.processGeneration = 1;
            src.deliveryKind = "loopback-gateway";
            src.mediaPath = req.track.path;
            src.queueOccurrenceId = req.track.queueOccurrenceId;
            src.reportContext = muzaiten::native::Json{
                {"stream_id", std::string(streamTag.empty() ? leaseId : streamTag)},
            };
            src.lease = {src.extensionId, leaseId, req.track.queueOccurrenceId, src.connectionId, 1, 1, expiresAtMs,
                         req.purpose != ResolvePurpose::Play && req.purpose != ResolvePurpose::Revalidate};
            liveLeases[leaseId] = src.lease;
            maxConcurrentLeases = std::max<int>(maxConcurrentLeases, static_cast<int>(liveLeases.size()));
            req.done({req.id, 0, Async::Status::Ok, std::move(src), {}});
            return leaseId;
        }

        void failNext(const std::string &code = "source_unavailable")
        {
            assert(!pending.empty());
            auto req = std::move(pending.front());
            pending.erase(pending.begin());
            req.done({req.id, 0, Async::Status::Failed, {}, {code, "Refresh failed"}});
        }

        struct ReadEntry {
            std::string leaseId;
            bool speculative = false;
        };

        int peakLiveLeases = 2;
        int concurrentReads = 2;
        int maxConcurrentLeases = 0;
        int maxProjectedLeases = 0;
        int maxConcurrentReads = 0;
        Async::RequestId nextReqId = 0;
        std::uint64_t nextReadToken = 0;
        int nextLeaseNum = 0;
        std::vector<PendingResolve> pending;
        std::vector<std::pair<std::string, ResolvePurpose>> resolvePurposes;
        std::vector<PlaybackSessionEvent> admittedEvents;
        std::unordered_map<std::string, MediaLease> liveLeases;
        std::unordered_map<std::uint64_t, ReadEntry> liveReads;
        std::vector<std::string> releasedLeases;
    };

    // Part 1: Already-armed successor nears expiry before boundary -> refreshes via Revalidate,
    // keeps gapless service handoff (not a fresh start), emits no duplicate prospective started,
    // and never leaks or double-holds a lease beyond peak_live_leases = 2.
    {
        auto *backend = new HandoffBackend();
        PlayerCore player(backend);
        CapacityGuardResolver resolver;
        std::int64_t fakeClock = 1'700'000'000'000LL;
        player.setClock([&] { return fakeClock; });
        player.setSessionClock([&] { return fakeClock; }, [&] { return fakeClock; });
        player.setMediaResolver(&resolver);
        std::vector<PlaybackSessionEvent> sessionEvents;
        player.playbackSessionEvent.connect([&](const PlaybackSessionEvent &ev) { sessionEvents.push_back(ev); });
        const auto detach = nt::makeScopeGuard([&] { player.setMediaResolver(nullptr); });

        player.resetQueue({
            makeExtTrack("example.refresh", "track-a", "Track A"),
            makeExtTrack("example.refresh", "track-b", "Track B"),
        });
        const std::string occB = player.queue().at(1).queueOccurrenceId;
        player.playAt(0);
        NT_COMPARE(resolver.pending.size(), 1);
        const std::string leaseA = resolver.completeNext("http://127.0.0.1/a", fakeClock + 3'600'000);
        NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);
        NT_COMPARE(backend->playUrls.size(), 1);
        const std::string sessionA = player.currentPlaybackSessionId();
        NT_VERIFY(!sessionA.empty());

        backend->triggerFirstAudio();
        NT_COMPARE(resolver.pending.size(), 1);
        NT_COMPARE(resolver.pending.front().purpose, ResolvePurpose::PrepareNext);
        const std::int64_t initialBExpiry = fakeClock + 225'000;
        const std::string leaseB1 = resolver.completeNext("http://127.0.0.1/b-v1", initialBExpiry, "b-v1");
        NT_VERIFY(!player.hasArmedServiceHandoff());

        // Enter the 8s arming window with enough margin above requiredUntil (210s < 225s) to arm.
        fakeClock += 172'000;
        backend->advancePosition(172'000);
        NT_VERIFY(player.hasArmedServiceHandoff());
        NT_COMPARE(backend->armCalls, 1);
        NT_COMPARE(resolver.admittedEvents.size(), 2); // Track A + prospective Track B
        const std::string sessionB = resolver.admittedEvents.back().sessionId;
        NT_COMPARE(resolver.admittedEvents.back().gaplessFrom, sessionA);

        // Time advances while armed so initialBExpiry is within the refresh lead window of requiredUntil.
        fakeClock += 12'000;
        backend->advancePosition(172'500);
        NT_COMPARE(resolver.pending.size(), 1);
        NT_COMPARE(resolver.pending.front().purpose, ResolvePurpose::Revalidate);
        NT_COMPARE(resolver.pending.front().track.queueOccurrenceId, occB);
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseB1));
        NT_VERIFY(!resolver.liveLeases.contains(leaseB1));
        NT_VERIFY(resolver.maxProjectedLeases <= resolver.peakLiveLeases);
        NT_VERIFY(resolver.maxConcurrentLeases <= resolver.peakLiveLeases);

        const std::string refreshedUrl("http://127.0.0.1/b-v2");
        const std::string leaseB2 = resolver.completeNext(refreshedUrl, fakeClock + 3'600'000, "b-v2");
        NT_VERIFY(player.hasArmedServiceHandoff());
        NT_COMPARE(backend->armCalls, 2);
        NT_COMPARE(backend->m_preparedOpeningUrl, refreshedUrl);
        // Re-arming after refresh must NOT commit a second prospective started or settle the first one.
        NT_COMPARE(resolver.admittedEvents.size(), 2);
        NT_VERIFY(std::ranges::none_of(sessionEvents, [&](const PlaybackSessionEvent &ev) {
            return ev.sessionId == sessionB && ev.kind == PlaybackSessionEvent::Kind::Ended;
        }));

        // Advance past the old handle's expiry and cross the boundary via gapless service handoff.
        fakeClock = initialBExpiry + 5'000;
        backend->triggerServiceHandoff();
        NT_COMPARE(backend->playUrls.size(), 1); // Service handoff, not a fresh play().
        NT_COMPARE(player.currentOccurrenceId(), occB);
        NT_COMPARE(player.activeSource().url, refreshedUrl);
        NT_COMPARE(player.activeSource().lease.leaseId, leaseB2);
        NT_COMPARE(player.currentPlaybackSessionId(), sessionB);
        NT_COMPARE(resolver.admittedEvents.size(), 2);
        const int startedForB = static_cast<int>(std::ranges::count_if(sessionEvents, [&](const PlaybackSessionEvent &ev) {
            return ev.occurrenceId == occB && ev.kind == PlaybackSessionEvent::Kind::Started;
        }));
        NT_COMPARE(startedForB, 1);
        NT_VERIFY(std::ranges::any_of(sessionEvents, [&](const PlaybackSessionEvent &ev) {
            return ev.sessionId == sessionA
                && ev.kind == PlaybackSessionEvent::Kind::Ended
                && ev.endReason == PlaybackSessionEvent::EndReason::Natural;
        }));

        player.stop();
        nj::EventLoop::requireCurrent().runOnce(0);
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseA));
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseB1));
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseB2));
        NT_VERIFY(resolver.liveLeases.empty());
        NT_VERIFY(resolver.liveReads.empty());
        NT_VERIFY(resolver.maxProjectedLeases <= resolver.peakLiveLeases);
        NT_VERIFY(resolver.maxConcurrentReads <= resolver.concurrentReads);
    }

    // Part 2: Unarmed prepared successor whose handle expires before the arming window
    // is refreshed ahead of the boundary and still completes as a gapless service handoff.
    {
        auto *backend = new HandoffBackend();
        PlayerCore player(backend);
        CapacityGuardResolver resolver;
        std::int64_t fakeClock = 1'700'000'000'000LL;
        player.setClock([&] { return fakeClock; });
        player.setSessionClock([&] { return fakeClock; }, [&] { return fakeClock; });
        player.setMediaResolver(&resolver);
        const auto detach = nt::makeScopeGuard([&] { player.setMediaResolver(nullptr); });

        player.resetQueue({
            makeExtTrack("example.refresh", "long-a", "Long A"),
            makeExtTrack("example.refresh", "short-b", "Short B"),
        });
        const std::string occB = player.queue().at(1).queueOccurrenceId;
        player.playAt(0);
        const std::string leaseA = resolver.completeNext("http://127.0.0.1/long-a", fakeClock + 3'600'000);
        backend->triggerFirstAudio();
        const std::string leaseB1 = resolver.completeNext("http://127.0.0.1/short-b-v1", fakeClock + 60'000);

        // Approaching the boundary well after leaseB1 expired: proactively refreshes before arming.
        fakeClock += 165'000;
        backend->advancePosition(165'000);
        NT_COMPARE(resolver.pending.size(), 1);
        NT_COMPARE(resolver.pending.front().purpose, ResolvePurpose::Revalidate);
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseB1));
        NT_VERIFY(resolver.maxProjectedLeases <= resolver.peakLiveLeases);

        const std::string refreshedUrl("http://127.0.0.1/short-b-v2");
        const std::string leaseB2 = resolver.completeNext(refreshedUrl, fakeClock + 3'600'000);

        fakeClock += 8'000;
        backend->advancePosition(173'000);
        NT_VERIFY(player.hasArmedServiceHandoff());
        NT_COMPARE(resolver.admittedEvents.size(), 2);

        backend->triggerServiceHandoff();
        NT_COMPARE(backend->playUrls.size(), 1);
        NT_COMPARE(player.currentOccurrenceId(), occB);
        NT_COMPARE(player.activeSource().url, refreshedUrl);
        NT_COMPARE(player.activeSource().lease.leaseId, leaseB2);

        player.stop();
        nj::EventLoop::requireCurrent().runOnce(0);
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseA));
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseB1));
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseB2));
        NT_VERIFY(resolver.liveLeases.empty());
        NT_VERIFY(resolver.liveReads.empty());
    }

    // Part 3: Failed pre-expiry refresh settles the unused prospective started cleanly
    // and leaves today's fresh boundary Revalidate fallback intact.
    {
        auto *backend = new HandoffBackend();
        PlayerCore player(backend);
        CapacityGuardResolver resolver;
        std::int64_t fakeClock = 1'700'000'000'000LL;
        player.setClock([&] { return fakeClock; });
        player.setSessionClock([&] { return fakeClock; }, [&] { return fakeClock; });
        player.setMediaResolver(&resolver);
        std::vector<PlaybackSessionEvent> sessionEvents;
        player.playbackSessionEvent.connect([&](const PlaybackSessionEvent &ev) { sessionEvents.push_back(ev); });
        const auto detach = nt::makeScopeGuard([&] { player.setMediaResolver(nullptr); });

        player.resetQueue({
            makeExtTrack("example.refresh", "fail-a", "Fail A"),
            makeExtTrack("example.refresh", "fail-b", "Fail B"),
        });
        const std::string occB = player.queue().at(1).queueOccurrenceId;
        player.playAt(0);
        const std::string leaseA = resolver.completeNext("http://127.0.0.1/fail-a", fakeClock + 3'600'000);
        backend->triggerFirstAudio();
        const std::string leaseB1 = resolver.completeNext("http://127.0.0.1/fail-b-v1", fakeClock + 225'000);

        fakeClock += 172'000;
        backend->advancePosition(172'000);
        NT_VERIFY(player.hasArmedServiceHandoff());
        const std::string abandonedSessionB = resolver.admittedEvents.back().sessionId;

        fakeClock += 12'000;
        backend->advancePosition(172'500);
        NT_COMPARE(resolver.pending.size(), 1);
        NT_COMPARE(resolver.pending.front().purpose, ResolvePurpose::Revalidate);
        resolver.failNext("source_unavailable");
        NT_VERIFY(!player.hasArmedServiceHandoff());
        NT_VERIFY(std::ranges::any_of(sessionEvents, [&](const PlaybackSessionEvent &ev) {
            return ev.sessionId == abandonedSessionB
                && ev.kind == PlaybackSessionEvent::Kind::Ended
                && ev.endReason == PlaybackSessionEvent::EndReason::Replaced
                && ev.audibleMs == 0 && ev.positionMs == 0;
        }));

        // Subsequent position updates must not spin-retry a failed refresh.
        backend->advancePosition(173'000);
        NT_VERIFY(resolver.pending.empty());

        // At natural end, today's fallback resolves Track B fresh with ResolvePurpose::Revalidate.
        backend->triggerNaturalEnd();
        NT_COMPARE(resolver.pending.size(), 1);
        NT_COMPARE(resolver.pending.front().purpose, ResolvePurpose::Revalidate);
        NT_COMPARE(resolver.pending.front().track.queueOccurrenceId, occB);
        const std::string leaseB2 = resolver.completeNext("http://127.0.0.1/fail-b-fallback", fakeClock + 3'600'000);
        NT_COMPARE(backend->playUrls.size(), 2);
        NT_COMPARE(player.currentOccurrenceId(), occB);
        NT_COMPARE(player.activeSource().lease.leaseId, leaseB2);

        player.stop();
        nj::EventLoop::requireCurrent().runOnce(0);
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseA));
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseB1));
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseB2));
        NT_VERIFY(resolver.liveLeases.empty());
        NT_VERIFY(resolver.liveReads.empty());
    }
}

void ExtensionLeasesReportingTest::mediaResolverConfinesLocalFileUrls()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string allowedDir = (dir.path() / "allowed").string();
    const std::string outsideDir = (dir.path() / "outside").string();
    std::error_code mkEc;
    fs::create_directories(allowedDir, mkEc);
    NT_VERIFY(!mkEc);
    fs::create_directories(outsideDir, mkEc);
    NT_VERIFY(!mkEc);
    const std::string insideFile = (fs::path(allowedDir) / "track.wav").string();
    const std::string outsideFile = (fs::path(outsideDir) / "secret.wav").string();
    const std::string escapeLink = (fs::path(allowedDir) / "escape.wav").string();
    for (const std::string &fp : {insideFile, outsideFile}) {
        NT_VERIFY(nt::writeFile(fp, "RIFF"));
    }
    fs::create_symlink(outsideFile, escapeLink, mkEc);
    NT_VERIFY(!mkEc);

    const auto expiry = currentEpochMs() + 600000;
    std::string returnedUrl;
    ExtensionMediaHooks hooks;
    hooks.allowedLocalRoots = [&](const std::string &) { return std::vector<std::string>{allowedDir}; };
    hooks.request = [&](std::string, std::string, muzaiten::native::Json, auto done, std::uint64_t) {
        const nj::Json handle{{"url", returnedUrl},
                                 {"expires_at_ms", expiry},
                                 {"report_context", nj::Json::object()}};
        done({1, 0, Async::Status::Ok, (nj::Json{{"handle", handle}}), {}});
        return 1;
    };
    ExtensionMediaResolver resolver(std::move(hooks));
    const Track track = makeExtTrack("example.local", "song-1");
    const auto resolveUrl = [&](const std::string &urlText) {
        returnedUrl = urlText;
        Async::Result<PlayableSource> res;
        resolver.resolve(track, ResolvePurpose::Play, QualityPolicy{}, [&](auto r) { res = std::move(r); });
        return res;
    };

    // Regular file inside allowedLocalRoots succeeds.
    NT_VERIFY(resolveUrl("file://" + insideFile).ok());
    // File outside allowedLocalRoots is rejected.
    NT_COMPARE(resolveUrl("file://" + outsideFile).error.code, std::string("invalid_media_handle"));
    // Symlink inside allowedLocalRoots pointing outside is rejected.
    NT_COMPARE(resolveUrl("file://" + escapeLink).error.code, std::string("invalid_media_handle"));
    // Special device file /dev/zero is rejected.
    NT_COMPARE(resolveUrl("file:///dev/zero").error.code, std::string("invalid_media_handle"));
}

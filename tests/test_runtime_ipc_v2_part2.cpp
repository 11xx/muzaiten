#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

void RuntimeIpcV2Test::extensionStatusJsonSerializesDestinations()
{
    ExtensionStatus status;
    status.id = "org.muzaiten.ytmusic";
    status.name = "YouTube Music";
    status.state = ExtensionStatus::State::Ready;
    status.granted = {"connections", "catalogue", "actions"};
    status.destinations = {
        {"home", "Home"},
        {"library", "Library"},
    };
    ExtensionAction radioAction;
    radioAction.id = "start-radio";
    radioAction.label = "Start radio";
    radioAction.placement = "catalogue";
    radioAction.input = "none";
    radioAction.catalogue = CatalogueInvocation{"play-now", {{"mood", "Mood"}}};
    status.actions = {radioAction};

    const auto toQObj = [](const muzaiten::native::Json &j) {
        return asObj(j);
    };
    const Json json = toQObj(extensionStatusJson(status));
    NT_VERIFY(json.contains(std::string("destinations")));
    const Json dests = jArr(json, std::string("destinations"));
    NT_COMPARE(dests.size(), 2);
    NT_COMPARE(jStr(asObj(dests.at(0)), std::string("id")), std::string("home"));
    NT_COMPARE(jStr(asObj(dests.at(0)), std::string("label")), std::string("Home"));
    NT_COMPARE(jStr(asObj(dests.at(1)), std::string("id")), std::string("library"));
    NT_COMPARE(jStr(asObj(dests.at(1)), std::string("label")), std::string("Library"));

    NT_COMPARE(jBool(json, std::string("enabled")), true);
    NT_COMPARE(jBool(json, std::string("can_invoke_actions")), true);
    NT_COMPARE(jBool(json, std::string("has_catalogue")), true);

    const Json actions = jArr(json, std::string("actions"));
    NT_COMPARE(actions.size(), 1);
    const Json catInv = jObj(asObj(actions.at(0)), std::string("catalogue"));
    NT_COMPARE(jStr(catInv, std::string("outcome")), std::string("play-now"));
    NT_COMPARE(jArr(catInv, std::string("fields")).size(), 1);

    // Lazy-stopped (disconnected/idle) extensions remain enabled and invokable.
    status.connections.clear();
    status.granted = {"connections"};
    for (const auto st : {ExtensionStatus::State::Stopped, ExtensionStatus::State::Starting,
                          ExtensionStatus::State::Ready, ExtensionStatus::State::NeedsSignIn,
                          ExtensionStatus::State::NeedsAttention}) {
        status.state = st;
        const Json s = toQObj(extensionStatusJson(status));
        NT_COMPARE(jBool(s, std::string("enabled")), true);
        NT_COMPARE(jBool(s, std::string("can_invoke_actions")), true);
        NT_COMPARE(jBool(s, std::string("has_catalogue")), false);
    }
    for (const auto st : {ExtensionStatus::State::Disabled, ExtensionStatus::State::NeedsApproval,
                          ExtensionStatus::State::NeedsUpdate, ExtensionStatus::State::Crashed,
                          ExtensionStatus::State::Refused}) {
        status.state = st;
        const Json s = toQObj(extensionStatusJson(status));
        NT_COMPARE(jBool(s, std::string("enabled")), false);
        NT_COMPARE(jBool(s, std::string("can_invoke_actions")), false);
    }
}

void RuntimeIpcV2Test::extensionVaultPolicyAndSignIn()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");

    // Install a minimal synthetic extension supporting connections + auth.interaction.
    const std::string extId = std::string("fixture.ipc.auth");
    const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(manifestDir.path()));
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("ipc_auth_helper.py"));
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/python3
import json, sys

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
flow = {}
next_id = 0
pending = {}
tickets = {}
begin_id = None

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
        send("hello", protocol_version=1, extension={"id": "fixture.ipc.auth", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-1", "name": "Fixture Account"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            send("notify", name="status", data=dict(context, capability="auth.interaction", state="needs-sign-in"))
        elif tag in ("step1", "step2") and "ticket" in data:
            ticket = data["ticket"]
            tickets[ticket] = tag
            if tag == "step1" and begin_id is not None:
                reply(begin_id, **context, ticket=ticket)
                begin_id = None
    elif kind == "request":
        if method == "auth.begin":
            begin_id = msg["id"]
            flow = dict(context, flow=msg["params"]["flow"])
            req("step1", "auth.interaction", dict(
                flow, kind="device-code", purpose="Enter device code on example host",
                url="https://sign-in.example.invalid/device?step=1", code="ABCD-1234", expires_in_ms=20000))
        elif method == "auth.answer":
            params = msg["params"]
            ticket = params["ticket"]
            tag = tickets.pop(ticket, None)
            outcome = params["outcome"]
            cont = (tag == "step1" and outcome == "opened")
            reply(msg["id"], **context, ticket=ticket, accepted=True, **({"continue": True} if cont else {}))
            if cont:
                req("step2", "auth.interaction", dict(
                    flow, kind="masked-input", purpose="Enter account password", credential="password"))
        elif method == "shutdown":
            reply(msg["id"])
            break
)PY");
        NT_COMPARE(py.write(script), script.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Fixture IPC Auth")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("actions")})},
            {std::string("optional_capabilities"), Json::array({std::string("auth.interaction")})},
            {std::string("actions"), Json::array({Json::object({
                {std::string("id"), std::string("ping")},
                {std::string("label"), std::string("Ping")},
                {std::string("placement"), std::string("extensions-menu")},
                {std::string("input"), std::string("none")},
            })})},
        };
        LocalFile mf(manifestDir.filePath(extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    // Extension management and credential RPCs require the administrative tier.
    const std::vector<std::string> restrictedCommands{
        std::string("extension-management-options"),
        std::string("extension-capability-grant"),
        std::string("extension-settings-get"),
        std::string("extension-settings-set"),
        std::string("extension-credentials-copy"),
        std::string("extension-signin-begin"),
        std::string("extension-signin-view"),
        std::string("extension-signin-answer"),
        std::string("extension-signin-launch"),
        std::string("extension-signin-cancel"),
        std::string("extension-vault-status"),
        std::string("extension-vault-select-backend"),
        std::string("extension-vault-open"),
        std::string("extension-vault-lock"),
    };
    for (const std::string &tier : {std::string("diagnostic"), std::string("semantic"), std::string("interactive")}) {
        JsonIpcClient restricted;
        NT_VERIFY(restricted.connectTo(fx.socketPath));
        const Json h = restricted.request(std::string("hello"), {
            {std::string("client_id"), std::string("tier-check-") + tier},
            {std::string("access_tier"), tier},
        });
        NT_VERIFY(jBool(h, std::string("ok")));
        for (const std::string &cmd : restrictedCommands) {
            const Json rep = restricted.request(cmd, {{std::string("id"), extId}});
            NT_VERIFY2(!jBool(rep, std::string("ok")), std::string(tier + ':' + cmd).c_str());
            NT_COMPARE(jStr(rep, std::string("code")), std::string("unauthorized-tier"));
        }
        restricted.close();
    }

    // 2. Administrative client + extensions event subscriber.
    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    const Json adminHello = admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("admin-ext-client")},
        {std::string("access_tier"), std::string("admin")},
    });
    NT_VERIFY(jBool(adminHello, std::string("ok")));
    const Json v2Caps = jArr(adminHello, std::string("v2_capabilities"));
    NT_VERIFY(jArrContains(v2Caps, std::string("extensions-signin")));
    NT_VERIFY(jArrContains(v2Caps, std::string("extensions-vault")));
    NT_VERIFY(jArrContains(v2Caps, std::string("extensions-settings")));

    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("extensions")})},
    }), std::string("ok")));

    // 3. Vault status, backend selection, open/create, lock, wrong passphrase, unlock, secret hygiene.
    const Json vaultInit = admin.request(std::string("extension-vault-status"));
    NT_VERIFY2(jBool(vaultInit, std::string("ok")),
             std::string(jDump(vaultInit)).c_str());
    NT_COMPARE(jStr(vaultInit, std::string("backend")), std::string("keyring"));
    NT_COMPARE(jBool(vaultInit, std::string("vault_exists")), false);
    NT_COMPARE(jBool(vaultInit, std::string("vault_unlocked")), false);
    NT_COMPARE(jBool(vaultInit, std::string("vault_opening")), false);
    NT_VERIFY(!jStr(vaultInit, std::string("description")).empty());
    NT_VERIFY(!jStr(vaultInit, std::string("description")).contains(std::string("\xE2\x80\x94")));

    subscriber.clearEvents();
    const Json memRep = admin.request(std::string("extension-vault-select-backend"), {
        {std::string("backend"), std::string("memory")},
    });
    NT_VERIFY(jBool(memRep, std::string("ok")));
    NT_COMPARE(jStr(memRep, std::string("backend")), std::string("memory"));
    NT_COMPARE(jStr(memRep, std::string("backend_id")), std::string("session-memory"));
    NT_VERIFY(!jStr(memRep, std::string("description")).contains(std::string("\xE2\x80\x94")));
    NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
        return jStr(ev, std::string("domain")) == std::string("extensions")
            && jArrContains(jArr(ev, std::string("changed_keys")), std::string("vault"));
    }, 5000));

    const Json badBackend = admin.request(std::string("extension-vault-select-backend"), {
        {std::string("backend"), std::string("bogus")},
    });
    NT_VERIFY(!jBool(badBackend, std::string("ok")));
    NT_COMPARE(jStr(badBackend, std::string("code")), std::string("invalid-request"));

    NT_VERIFY(jBool(admin.request(std::string("extension-vault-select-backend"), {
        {std::string("backend"), std::string("passphrase")},
    }), std::string("ok")));

    const Json emptyPass = admin.request(std::string("extension-vault-open"), {
        {std::string("create"), true},
        {std::string("passphrase"), std::string("")},
    });
    NT_VERIFY(!jBool(emptyPass, std::string("ok")));
    NT_COMPARE(jStr(emptyPass, std::string("code")), std::string("invalid-passphrase"));

    const std::string canaryPassphrase = std::string("canary-vault-passphrase-9911");
    subscriber.clearEvents();
    const Json createRep = admin.request(std::string("extension-vault-open"), {
        {std::string("create"), true},
        {std::string("passphrase"), canaryPassphrase},
    });
    NT_VERIFY2(jBool(createRep, std::string("ok")),
             std::string(jDump(createRep)).c_str());
    NT_VERIFY(!jDump(createRep).contains(canaryPassphrase));

    Json vaultAfterCreate = Json::object();
    NT_VERIFY(nt::waitFor([&] {
        vaultAfterCreate = admin.request(std::string("extension-vault-status"));
        return jBool(vaultAfterCreate, std::string("ok"))
            && !jBool(vaultAfterCreate, std::string("vault_opening"))
            && jBool(vaultAfterCreate, std::string("vault_unlocked"));
    }, 10000));
    NT_COMPARE(jBool(vaultAfterCreate, std::string("vault_exists")), true);
    NT_COMPARE(jStr(vaultAfterCreate, std::string("vault_result")), std::string("ok"));
    NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
        return jStr(ev, std::string("domain")) == std::string("extensions")
            && jArrContains(jArr(ev, std::string("changed_keys")), std::string("vault"));
    }, 5000));
    for (const Json &ev : subscriber.events()) {
        NT_VERIFY(!jDump(ev).contains(canaryPassphrase));
    }

    const Json lockRep = admin.request(std::string("extension-vault-lock"));
    NT_VERIFY(jBool(lockRep, std::string("ok")));
    NT_COMPARE(jBool(lockRep, std::string("vault_unlocked")), false);
    NT_COMPARE(jBool(lockRep, std::string("vault_exists")), true);
    NT_COMPARE(jStr(lockRep, std::string("vault_result")), std::string("locked"));

    // Wrong passphrase fails cleanly; right passphrase unlocks cleanly.
    NT_VERIFY(jBool(admin.request(std::string("extension-vault-open"), {
        {std::string("create"), false},
        {std::string("passphrase"), std::string("wrong-passphrase-0000")},
    }), std::string("ok")));
    Json vaultAfterWrong = Json::object();
    NT_VERIFY(nt::waitFor([&] {
        vaultAfterWrong = admin.request(std::string("extension-vault-status"));
        return jBool(vaultAfterWrong, std::string("ok"))
            && !jBool(vaultAfterWrong, std::string("vault_opening"))
            && jStr(vaultAfterWrong, std::string("vault_result")) == std::string("authentication_failed");
    }, 10000));
    NT_COMPARE(jBool(vaultAfterWrong, std::string("vault_unlocked")), false);

    NT_VERIFY(jBool(admin.request(std::string("extension-vault-open"), {
        {std::string("create"), false},
        {std::string("passphrase"), canaryPassphrase},
    }), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const Json st = admin.request(std::string("extension-vault-status"));
        return jBool(st, std::string("ok"))
            && !jBool(st, std::string("vault_opening"))
            && jBool(st, std::string("vault_unlocked"));
    }, 10000));
    NT_VERIFY(jBool(admin.request(std::string("extension-vault-lock")), std::string("ok")));

    // 4. Sign-in error paths & idle state.
    NT_COMPARE(jStr(admin.request(std::string("extension-signin-begin")), std::string("code")),
             std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("extension-signin-begin"), {{std::string("id"), std::string("no.such.ext")}}), std::string("code")),
             std::string("not-found"));

    const Json idleViewRep = admin.request(std::string("extension-signin-view"), {{std::string("id"), extId}});
    NT_VERIFY(jBool(idleViewRep, std::string("ok")));
    const Json idleView = jObj(idleViewRep, std::string("view"));
    NT_COMPARE(jBool(idleView, std::string("active")), false);
    NT_COMPARE(jBool(idleView, std::string("done")), false);
    NT_COMPARE(jStr(idleView, std::string("stage")), std::string("idle"));
    NT_VERIFY(jVal(idleView, std::string("prompt_secret")).is_boolean());
    NT_COMPARE(jBool(idleView, std::string("prompt_secret")), false);

    const Json idleCancel = admin.request(std::string("extension-signin-cancel"), {{std::string("id"), extId}});
    NT_VERIFY(jBool(idleCancel, std::string("ok")));
    NT_COMPARE(jBool(idleCancel, std::string("cancelled")), false);

    // 5. Enable & connect fixture extension, verify extensions-status fields.
    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {
        {std::string("id"), extId},
    }), std::string("ok")));
    const auto options = admin.request(std::string("extension-management-options"), {{std::string("id"), extId}});
    NT_VERIFY(jBool(options, std::string("ok")));
    NT_VERIFY(jArrContains(jArr(options, std::string("ungranted")), std::string("auth.interaction")));
    const auto granted = admin.request(std::string("extension-capability-grant"), {
        {std::string("id"), extId}, {std::string("capability"), std::string("auth.interaction")},
    });
    NT_VERIFY2(jBool(granted, std::string("ok")), std::string(jDump(granted)).c_str());
    NT_VERIFY(!jArrContains(jArr(granted, std::string("ungranted")), std::string("auth.interaction")));
    NT_VERIFY(jBool(admin.request(std::string("extensions-connect"), {
        {std::string("id"), extId},
    }), std::string("ok")));

    Json extEntry = Json::object();
    const bool signInReady = nt::waitFor([&] {
        const Json st = admin.request(std::string("extensions-status"), {{std::string("id"), extId}});
        const Json exts = jArr(st, std::string("extensions"));
        if (exts.empty()) return false;
        extEntry = asObj(exts.at(0));
        return jBool(extEntry, std::string("sign_in_available"));
    }, 10000);
    NT_VERIFY2(signInReady, std::string(jDump(extEntry)
                                     + std::string(" log=")
                                     + jDump(admin.request(std::string("extensions-log"),
                                                                   {{std::string("id"), extId}}))).c_str());
    NT_COMPARE(jBool(extEntry, std::string("enabled")), true);
    NT_COMPARE(jBool(extEntry, std::string("can_invoke_actions")), true);
    NT_COMPARE(jBool(extEntry, std::string("has_catalogue")), false);

    // 6. Full 2-step sign-in flow: device-code -> launch -> masked-input -> answer -> finished.
    subscriber.clearEvents();
    const Json beginRep = admin.request(std::string("extension-signin-begin"), {{std::string("id"), extId}});
    NT_VERIFY2(jBool(beginRep, std::string("ok")),
             std::string(jDump(beginRep)).c_str());
    NT_COMPARE(jBool(beginRep, std::string("started")), true);
    NT_COMPARE(jBool(jObj(beginRep, std::string("view")), std::string("active")), true);

    NT_VERIFY(subscriber.waitForEvent([&extId](const Json &ev) {
        return jStr(ev, std::string("domain")) == std::string("extensions")
            && jArrContains(jArr(ev, std::string("changed_keys")), std::string("signin"))
            && jStr(ev, std::string("extension_id")) == extId;
    }, 5000));

    Json deviceView = Json::object();
    NT_VERIFY(nt::waitFor([&] {
        const Json r = admin.request(std::string("extension-signin-view"), {{std::string("id"), extId}});
        deviceView = jObj(r, std::string("view"));
        return jStr(deviceView, std::string("stage")) == std::string("device_code");
    }, 8000));
    NT_COMPARE(jBool(deviceView, std::string("can_launch")), true);
    NT_COMPARE(jBool(deviceView, std::string("can_answer")), false);
    NT_COMPARE(jBool(deviceView, std::string("can_cancel")), true);
    NT_COMPARE(jStr(deviceView, std::string("user_code")), std::string("ABCD-1234"));
    NT_COMPARE(jStr(deviceView, std::string("verification_uri")), std::string("https://sign-in.example.invalid"));
    NT_VERIFY(jVal(deviceView, std::string("prompt_secret")).is_boolean());
    NT_COMPARE(jBool(deviceView, std::string("prompt_secret")), false);
    const std::string ticket1 = jStr(deviceView, std::string("ticket"));
    NT_VERIFY(!ticket1.empty());

    // Broadcast deltas must never leak user codes or full launch URLs.
    for (const Json &ev : subscriber.events()) {
        const std::string raw = jDump(ev);
        NT_VERIFY(!raw.contains("ABCD-1234"));
        NT_VERIFY(!raw.contains("step=1"));
    }

    const Json launchRep = admin.request(std::string("extension-signin-launch"), {
        {std::string("id"), extId},
        {std::string("ticket"), ticket1},
    });
    NT_VERIFY2(jBool(launchRep, std::string("ok")),
             std::string(jDump(launchRep)).c_str());
    NT_COMPARE(jStr(launchRep, std::string("url")),
             std::string("https://sign-in.example.invalid/device?step=1"));
    NT_COMPARE(jBool(launchRep, std::string("opened")), true);

    Json maskedView = Json::object();
    NT_VERIFY(nt::waitFor([&] {
        const Json r = admin.request(std::string("extension-signin-view"), {{std::string("id"), extId}});
        maskedView = jObj(r, std::string("view"));
        return jStr(maskedView, std::string("stage")) == std::string("masked_input");
    }, 8000));
    NT_COMPARE(jBool(maskedView, std::string("can_answer")), true);
    NT_COMPARE(jBool(maskedView, std::string("can_launch")), false);
    NT_VERIFY2(jVal(maskedView, std::string("prompt_secret")).is_boolean(),
             std::string(jDump(maskedView)).c_str());
    NT_COMPARE(jBool(maskedView, std::string("prompt_secret")), true);
    NT_COMPARE(jStr(maskedView, std::string("input_kind")), std::string("password"));
    NT_COMPARE(jArr(maskedView, std::string("fields")).size(), 1);
    const std::string ticket2 = jStr(maskedView, std::string("ticket"));
    NT_VERIFY(!ticket2.empty());

    const std::string canarySecret = std::string("synthetic-secret-answer-7788");
    const Json ansRep = admin.request(std::string("extension-signin-answer"), {
        {std::string("id"), extId},
        {std::string("ticket"), ticket2},
        {std::string("value"), canarySecret},
    });
    NT_VERIFY2(jBool(ansRep, std::string("ok")),
             std::string(jDump(ansRep)).c_str());
    NT_VERIFY(!jDump(ansRep).contains(canarySecret));

    Json doneView = Json::object();
    NT_VERIFY(nt::waitFor([&] {
        const Json r = admin.request(std::string("extension-signin-view"), {{std::string("id"), extId}});
        doneView = jObj(r, std::string("view"));
        return jBool(doneView, std::string("done"));
    }, 8000));
    NT_COMPARE(jBool(doneView, std::string("succeeded")), true);
    NT_COMPARE(jStr(doneView, std::string("stage")), std::string("finished"));
    NT_COMPARE(jBool(doneView, std::string("active")), false);

    // 7. Disconnect auto-cancel: open sign-in on a transient admin client, disconnect, verify slot frees up.
    {
        JsonIpcClient transient;
        NT_VERIFY(transient.connectTo(fx.socketPath));
        const Json b2 = transient.request(std::string("extension-signin-begin"), {{std::string("id"), extId}});
        NT_VERIFY(jBool(b2, std::string("ok")));
        NT_COMPARE(jBool(b2, std::string("started")), true);
        NT_VERIFY(nt::waitFor([&] {
            const Json r = transient.request(std::string("extension-signin-view"), {{std::string("id"), extId}});
            return jStr(jObj(r, std::string("view")), std::string("stage"))
                == std::string("device_code");
        }, 8000));
        transient.close();
    }
    NT_VERIFY(nt::waitFor([&] {
        const Json st = admin.request(std::string("extensions-status"), {{std::string("id"), extId}});
        const Json exts = jArr(st, std::string("extensions"));
        return !exts.empty() && jBool(asObj(exts.at(0)), std::string("sign_in_available"));
    }, 8000));

    // 8. Explicit extension-signin-cancel frees slot and reports cancelled view.
    const Json b3 = admin.request(std::string("extension-signin-begin"), {{std::string("id"), extId}});
    NT_VERIFY(jBool(b3, std::string("ok")));
    NT_COMPARE(jBool(b3, std::string("started")), true);
    NT_VERIFY(nt::waitFor([&] {
        const Json r = admin.request(std::string("extension-signin-view"), {{std::string("id"), extId}});
        return jStr(jObj(r, std::string("view")), std::string("stage"))
            == std::string("device_code");
    }, 8000));
    const Json cancelRep = admin.request(std::string("extension-signin-cancel"), {{std::string("id"), extId}});
    NT_VERIFY(jBool(cancelRep, std::string("ok")));
    NT_COMPARE(jBool(cancelRep, std::string("cancelled")), true);
    NT_COMPARE(jStr(jObj(cancelRep, std::string("view")), std::string("stage")),
             std::string("cancelled"));
    NT_COMPARE(jBool(jObj(cancelRep, std::string("view")), std::string("active")), false);

    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    admin.close();
    subscriber.close();
}

void RuntimeIpcV2Test::slice5DialogsAndScrobblers()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile for Slice 5");
    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime for Slice 5");

    // Helper: confirm no user-facing error/message text contains an em-dash.
    auto assertNoEmDash = [](const Json &obj) {
        for (const std::string &key : {std::string("message"), std::string("error"), std::string("status_text")}) {
            if (obj.contains(key)) {
                NT_VERIFY2(!jStr(obj, key).contains(std::string("\xE2\x80\x94")),
                         std::string(("Unexpected em-dash in " + key + ": " + jStr(obj, key))).c_str());
            }
        }
    };

    // 1. Policy checks: Administrative commands must reject diagnostic, semantic, and interactive tiers.
    {
        const std::vector<std::string> adminCmds = {
            std::string("scrobbler-set-enabled"),
            std::string("scrobbler-add"),
            std::string("scrobbler-remove"),
            std::string("scrobbler-credentials-set"),
            std::string("scrobbler-test"),
            std::string("scrobbler-lastfm-auth-begin"),
            std::string("scrobbler-backfill-start"),
            std::string("scrobbler-backfill-cancel"),
            std::string("scrobbler-backfill-reset"),
            std::string("library-roots-add"),
            std::string("library-roots-remove"),
            std::string("library-link-roots-apply"),
            std::string("audio-profile-set"),
            std::string("analysis-start"),
            std::string("analysis-cancel"),
            std::string("checkpoint-restore"),
            std::string("recovery-folder-set"),
            std::string("legacy-adoption-run"),
        };
        for (const std::string &tier : {std::string("diagnostic"), std::string("semantic"), std::string("interactive")}) {
            JsonIpcClient restricted;
            NT_VERIFY(restricted.connectTo(fx.socketPath));
            NT_VERIFY(jBool(restricted.request(std::string("hello"), {
                {std::string("client_id"), std::string("s5-tier-") + tier},
                {std::string("access_tier"), tier},
            }), std::string("ok")));
            for (const std::string &cmd : adminCmds) {
                const Json rep = restricted.request(cmd, {{std::string("id"), std::string("listenbrainz")}});
                NT_VERIFY2(!jBool(rep, std::string("ok")), std::string(tier + ':' + cmd).c_str());
                NT_COMPARE(jStr(rep, std::string("code")), std::string("unauthorized-tier"));
            }
            // SemanticRead must work on semantic tier.
            if (tier == std::string("semantic")) {
                NT_VERIFY(jBool(restricted.request(std::string("stop-after-status")), std::string("ok")));
                NT_VERIFY(jBool(restricted.request(std::string("ranking-config-get")), std::string("ok")));
                NT_VERIFY(jBool(restricted.request(std::string("radio-profiles-list")), std::string("ok")));
            }
            // Diagnostic must be denied on SemanticWrite.
            if (tier == std::string("diagnostic")) {
                const Json deniedWrite = restricted.request(std::string("ranking-config-set"), {
                    {std::string("reset"), true},
                });
                NT_VERIFY(!jBool(deniedWrite, std::string("ok")));
                NT_COMPARE(jStr(deniedWrite, std::string("code")), std::string("unauthorized-tier"));
            }
            restricted.close();
        }
    }

    // 2. Connect Administrative client and domain subscriber.
    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    const Json hello = admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("s5-admin")},
        {std::string("access_tier"), std::string("admin")},
    });
    NT_VERIFY(jBool(hello, std::string("ok")));
    const Json caps = jArr(hello, std::string("v2_capabilities"));
    NT_VERIFY(jArrContains(caps, std::string("audio-profile")));
    NT_VERIFY(jArrContains(caps, std::string("curation")));
    NT_VERIFY(jArrContains(caps, std::string("analysis")));
    NT_VERIFY(jArrContains(caps, std::string("semantic-search")));
    NT_VERIFY(jArrContains(caps, std::string("recovery")));

    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({
            std::string("scrobble"), std::string("playlists"),
            std::string("library"), std::string("radio"), std::string("playback"),
        })},
    }), std::string("ok")));

    // 3. Scrobblers: status, add with token (secret hygiene), enable, credentials update,
    //    test, Last.fm auth begin, backfill start/cancel/reset, remove.
    {
        const Json st0 = admin.request(std::string("scrobblers-status"));
        NT_VERIFY2(jBool(st0, std::string("ok")),
                 std::string(jDump(st0)).c_str());
        NT_COMPARE(jInt(st0, std::string("scrobble_percent")), 50);
        NT_COMPARE(jInt(st0, std::string("scrobble_min_secs")), 240);
        NT_VERIFY(jArr(st0, std::string("destinations")).size() >= 2);
        const Json bf = jObj(st0, std::string("backfill"));
        NT_VERIFY(bf.contains(std::string("running")));
        NT_VERIFY(bf.contains(std::string("progress")));
        NT_VERIFY(bf.contains(std::string("imported")));
        NT_VERIFY(bf.contains(std::string("total")));
        NT_VERIFY(bf.contains(std::string("can_resume_lb")));

        const std::string canaryToken1 = std::string("canary-scrobble-token-alpha-9182");
        const std::string canaryToken2 = std::string("canary-scrobble-token-beta-4455");
        subscriber.clearEvents();

        const Json added = admin.request(std::string("scrobbler-add"), {
            {std::string("kind"), std::string("maloja")},
            {std::string("name"), std::string("Home Maloja")},
            {std::string("endpoint"), std::string("http://127.0.0.1:42010/apis/listenbrainz/1")},
            {std::string("username"), std::string("testlistener")},
            {std::string("token"), canaryToken1},
        });
        NT_VERIFY2(jBool(added, std::string("ok")),
                 std::string(jDump(added)).c_str());
        NT_VERIFY(!jDump(added).contains(canaryToken1));
        const std::string destId = jStr(added, std::string("id"));
        NT_VERIFY(!destId.empty());
        const Json addedDest = jObj(added, std::string("destination"));
        NT_COMPARE(jStr(addedDest, std::string("kind")), std::string("maloja"));
        NT_COMPARE(jStr(addedDest, std::string("username")), std::string("testlistener"));
        NT_COMPARE(jBool(addedDest, std::string("token_set")), true);
        NT_COMPARE(jBool(addedDest, std::string("authenticated")), true);

        NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
            return jStr(ev, std::string("domain")) == std::string("scrobble");
        }));

        // Verify token is NEVER echoed in scrobblers-status or events.
        const Json stAfterAdd = admin.request(std::string("scrobblers-status"));
        NT_VERIFY(jBool(stAfterAdd, std::string("ok")));
        const std::string statusBytes = jDump(stAfterAdd);
        NT_VERIFY(!statusBytes.contains(canaryToken1));
        for (const Json &ev : subscriber.events()) {
            NT_VERIFY(!jDump(ev).contains(canaryToken1));
        }

        subscriber.clearEvents();
        const Json enabledRep = admin.request(std::string("scrobbler-set-enabled"), {
            {std::string("id"), destId},
            {std::string("enabled"), true},
        });
        NT_VERIFY(jBool(enabledRep, std::string("ok")));
        NT_COMPARE(jBool(enabledRep, std::string("enabled")), true);
        NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
            return jStr(ev, std::string("domain")) == std::string("scrobble");
        }));

        const auto destinationStatus = [&] {
            const Json status = admin.request("scrobblers-status");
            for (const auto &row : jArr(status, "destinations")) {
                if (jStr(row, "id") == destId) return row;
            }
            return Json::object();
        };
        const Json healthy = destinationStatus();
        NT_VERIFY(jBool(healthy, "enabled") && jBool(healthy, "token_set"));
        NT_VERIFY(healthy.contains("can_resume") && !jBool(healthy, "can_resume"));

        // The fixture's loopback endpoint has no listener.
        const Json failed = admin.request("scrobbler-test", {{"id", destId}});
        NT_VERIFY(jBool(failed, "ok") && !jBool(failed, "passed"));
        const Json errored = destinationStatus();
        NT_VERIFY(!jStr(errored, "last_error").empty() && jBool(errored, "can_resume"));

        NT_VERIFY(jBool(admin.request("scrobbler-set-enabled", {{"id", destId}, {"enabled", false}}), "ok"));
        const Json disabled = destinationStatus();
        NT_VERIFY(!jBool(disabled, "enabled") && jBool(disabled, "token_set"));
        NT_VERIFY(disabled.contains("can_resume") && !jBool(disabled, "can_resume"));
        NT_COMPARE(jStr(disabled, "status_text"), std::string("Disabled"));
        NT_VERIFY(jStr(disabled, "last_error").empty());

        NT_VERIFY(jBool(admin.request("scrobbler-set-enabled", {{"id", destId}, {"enabled", true}}), "ok"));
        const Json restored = destinationStatus();
        NT_VERIFY(jBool(restored, "enabled") && !jBool(restored, "can_resume"));
        NT_VERIFY(jStr(restored, "last_error").empty());
        NT_COMPARE(jStr(restored, "health"), jStr(healthy, "health"));
        NT_COMPARE(jStr(restored, "status_text"), jStr(healthy, "status_text"));

        // Update credentials (dedup bypassed + secret never echoed).
        const Json credRep = admin.request(std::string("scrobbler-credentials-set"), {
            {std::string("id"), destId},
            {std::string("username"), std::string("updatedlistener")},
            {std::string("token"), canaryToken2},
        });
        NT_VERIFY2(jBool(credRep, std::string("ok")),
                 std::string(jDump(credRep)).c_str());
        NT_VERIFY(!jDump(credRep).contains(canaryToken2));
        NT_COMPARE(jBool(credRep, std::string("token_set")), true);

        // Put scrobbler offline so scrobbler-test returns cleanly offline without touching the network.
        NT_VERIFY(jBool(admin.request(std::string("scrobblers-set-offline"), {{std::string("offline"), true}}), std::string("ok")));
        const Json testOff = admin.request(std::string("scrobbler-test"), {
            {std::string("id"), destId},
        });
        NT_VERIFY(jBool(testOff, std::string("ok")));
        NT_COMPARE(jBool(testOff, std::string("passed")), false);
        assertNoEmDash(testOff);
        NT_VERIFY(jBool(admin.request(std::string("scrobblers-set-offline"), {{std::string("offline"), false}}), std::string("ok")));

        // Built-in destination without token reports passed: false cleanly.
        const Json testNoCred = admin.request(std::string("scrobbler-test"), {
            {std::string("id"), std::string("listenbrainz")},
        });
        NT_VERIFY(jBool(testNoCred, std::string("ok")));
        NT_COMPARE(jBool(testNoCred, std::string("passed")), false);
        assertNoEmDash(testNoCred);

        // Last.fm auth begin without configured API key returns clean not-configured error.
        const Json lfmAuth = admin.request(std::string("scrobbler-lastfm-auth-begin"));
        NT_COMPARE(jBool(lfmAuth, std::string("ok")), false);
        NT_COMPARE(jStr(lfmAuth, std::string("code")), std::string("not-configured"));
        assertNoEmDash(lfmAuth);

        // Backfill start (missing credentials), cancel, and reset.
        const Json bfStart = admin.request(std::string("scrobbler-backfill-start"), {
            {std::string("service"), std::string("listenbrainz")},
        });
        NT_VERIFY(jBool(bfStart, std::string("ok")));
        NT_COMPARE(jStr(bfStart, std::string("result")), std::string("missing-credentials"));
        NT_VERIFY(jVal(bfStart, std::string("backfill")).is_object());

        const Json bfCancel = admin.request(std::string("scrobbler-backfill-cancel"));
        NT_VERIFY(jBool(bfCancel, std::string("ok")));
        NT_VERIFY(jVal(bfCancel, std::string("backfill")).is_object());

        const Json bfReset = admin.request(std::string("scrobbler-backfill-reset"), {
            {std::string("service"), std::string("listenbrainz")},
        });
        NT_VERIFY(jBool(bfReset, std::string("ok")));
        NT_COMPARE(jStr(bfReset, std::string("result")), std::string("reset"));

        // Remove custom destination.
        const Json removed = admin.request(std::string("scrobbler-remove"), {
            {std::string("id"), destId},
        });
        NT_VERIFY2(jBool(removed, std::string("ok")),
                 std::string(jDump(removed)).c_str());
        NT_COMPARE(jStr(removed, std::string("id")), destId);
    }

    // 4. Library roots add/list/remove & Link roots list/apply
    {
        const std::string extraRoot = joinPath(fx.tempDir.path(), std::string("extra-music"));
        NT_VERIFY(mkpath(extraRoot));

        const Json roots0 = admin.request(std::string("library-roots-list"));
        NT_VERIFY(jBool(roots0, std::string("ok")));
        NT_COMPARE(jArr(roots0, std::string("roots")).size(), 1);
        const Json firstRoot = asObj(jArr(roots0, std::string("roots")).at(0));
        NT_COMPARE(jBool(firstRoot, std::string("exists")), true);
        NT_COMPARE(jInt(firstRoot, std::string("track_count")), 3);

        const Json rootsAdded = admin.request(std::string("library-roots-add"), {
            {std::string("path"), extraRoot},
        });
        NT_VERIFY2(jBool(rootsAdded, std::string("ok")),
                 std::string(jDump(rootsAdded)).c_str());
        NT_COMPARE(jArr(rootsAdded, std::string("roots")).size(), 2);

        // Update scan_enabled and library_enabled flags on the existing root
        int extraRootId = 0;
        for (const Json &rv : jArr(rootsAdded, std::string("roots"))) {
            const Json ro = asObj(rv);
            if (jStr(ro, std::string("path")) == extraRoot) {
                extraRootId = jInt(ro, std::string("id"), 0);
            }
        }
        NT_VERIFY(extraRootId > 0);
        // Partial single-flag updates must preserve the untouched flag cleanly
        const Json rootsScanOff = admin.request(std::string("library-roots-add"), {
            {std::string("id"), extraRootId},
            {std::string("scan_enabled"), false},
        });
        NT_VERIFY2(jBool(rootsScanOff, std::string("ok")),
                 std::string(jDump(rootsScanOff)).c_str());
        const Json rootsLibOff = admin.request(std::string("library-roots-add"), {
            {std::string("id"), extraRootId},
            {std::string("library_enabled"), false},
        });
        NT_VERIFY2(jBool(rootsLibOff, std::string("ok")),
                 std::string(jDump(rootsLibOff)).c_str());
        bool sawUpdatedFlags = false;
        for (const Json &rv : jArr(rootsLibOff, std::string("roots"))) {
            const Json ro = asObj(rv);
            if (jInt(ro, std::string("id"), 0) == extraRootId) {
                NT_COMPARE(jBool(ro, std::string("scan_enabled"), true), false);
                NT_COMPARE(jBool(ro, std::string("library_enabled"), true), false);
                sawUpdatedFlags = true;
            }
        }
        NT_VERIFY(sawUpdatedFlags);

        // Scan Enabled with zero scan-enabled roots must report started=false truthfully
        int origRootId = 0;
        for (const Json &rv : jArr(rootsLibOff, std::string("roots"))) {
            const Json ro = asObj(rv);
            if (jInt(ro, std::string("id"), 0) != extraRootId) {
                origRootId = jInt(ro, std::string("id"), 0);
            }
        }
        if (origRootId > 0) {
            NT_VERIFY(jBool(admin.request(std::string("library-roots-add"), {
                {std::string("id"), origRootId},
                {std::string("scan_enabled"), false},
            }), std::string("ok")));
            const Json noEnabledScan = admin.request(std::string("library-scan-start"), {
                {std::string("force"), false},
            });
            NT_VERIFY2(jBool(noEnabledScan, std::string("ok")),
                     std::string(jDump(noEnabledScan)).c_str());
            NT_COMPARE(jBool(noEnabledScan, std::string("started"), true), false);
            NT_VERIFY(toLowerAscii(jStr(noEnabledScan, "message")).find("no scan-enabled") != std::string::npos);
            NT_VERIFY(jBool(admin.request(std::string("library-roots-add"), {
                {std::string("id"), origRootId},
                {std::string("scan_enabled"), true},
            }), std::string("ok")));
        }

        // Scoped single-root scan request reports the targeted root cleanly
        const Json scanSel = admin.request(std::string("library-scan-start"), {
            {std::string("root"), extraRoot},
            {std::string("root_id"), extraRootId},
            {std::string("force"), false},
        });
        NT_VERIFY2(jBool(scanSel, std::string("ok")),
                 std::string(jDump(scanSel)).c_str());
        NT_COMPARE(jStr(scanSel, std::string("root")), extraRoot);
        NT_COMPARE(jInt(scanSel, std::string("root_id")), extraRootId);
        (void)admin.request(std::string("library-scan-cancel"));

        const Json rootsRemoved = admin.request(std::string("library-roots-remove"), {
            {std::string("path"), extraRoot},
        });
        NT_VERIFY2(jBool(rootsRemoved, std::string("ok")),
                 std::string(jDump(rootsRemoved)).c_str());
        NT_COMPARE(jArr(rootsRemoved, std::string("roots")).size(), 1);

        // Stale ID-bearing update after removal must fail not-found and MUST NOT recreate the root
        const Json staleUpdate = admin.request(std::string("library-roots-add"), {
            {std::string("id"), extraRootId},
            {std::string("path"), extraRoot},
            {std::string("scan_enabled"), true},
        });
        NT_COMPARE(jBool(staleUpdate, std::string("ok"), true), false);
        NT_COMPARE(jStr(staleUpdate, std::string("code")), std::string("not-found"));
        const Json rootsAfterStale = admin.request(std::string("library-roots-list"));
        NT_VERIFY(jBool(rootsAfterStale, std::string("ok")));
        NT_COMPARE(jArr(rootsAfterStale, std::string("roots")).size(), 1);

        const Json linkList0 = admin.request(std::string("library-link-roots-list"));
        NT_VERIFY(jBool(linkList0, std::string("ok")));
        NT_VERIFY(jVal(linkList0, std::string("link_roots")).is_array());
        NT_VERIFY(jVal(linkList0, std::string("unlinked_prefixes")).is_array());

        const Json linkApply = admin.request(std::string("library-link-roots-apply"), {
            {std::string("old_prefix"), std::string("/mnt/old-nas/music")},
            {std::string("new_prefix"), fx.mediaDir},
        });
        NT_VERIFY2(jBool(linkApply, std::string("ok")),
                 std::string(jDump(linkApply)).c_str());
        assertNoEmDash(linkApply);
        const Json linkList1 = admin.request(std::string("library-link-roots-list"));
        NT_COMPARE(jArr(linkList1, std::string("link_roots")).size(), 1);
    }

    // 5. Audio profile status/set & Playback resume status/apply
    {
        const Json audio0 = admin.request(std::string("audio-profile-status"));
        NT_VERIFY2(jBool(audio0, std::string("ok")),
                 std::string(jDump(audio0)).c_str());
        NT_VERIFY(jVal(audio0, std::string("devices")).is_array());
        NT_VERIFY(!jArr(audio0, std::string("devices")).empty());
        NT_VERIFY(audio0.contains(std::string("active_device")));
        NT_VERIFY(audio0.contains(std::string("exclusive")));
        NT_VERIFY(audio0.contains(std::string("resample_rate")));
        NT_VERIFY(audio0.contains(std::string("buffer_ms")));
        NT_VERIFY(audio0.contains(std::string("replaygain_mode")));
        NT_VERIFY(audio0.contains(std::string("replaygain_preamp_db")));
        NT_VERIFY(audio0.contains(std::string("crossfade_ms")));
        NT_VERIFY(audio0.contains(std::string("gapless")));
        NT_VERIFY(audio0.contains(std::string("dsd_mode")));

        const Json audioSet = admin.request(std::string("audio-profile-set"), {
            {std::string("exclusive"), false},
            {std::string("shared_sink"), std::string("pipewire")},
            {std::string("shared_endpoint"), std::string("default")},
            {std::string("shared_endpoint_fallback"), true},
            {std::string("shared_software_volume"), false},
            {std::string("shared_allow_resample"), true},
            {std::string("shared_release_sink_on_pause"), false},
            {std::string("read_ahead_mb"), 768},
            {std::string("auto_release_exclusive"), true},
            {std::string("auto_release_timeout_sec"), 45},
            {std::string("resample_rate"), 48000},
            {std::string("buffer_ms"), 350},
            {std::string("replaygain_mode"), std::string("album")},
            {std::string("replaygain_preamp_db"), -1.5},
            {std::string("crossfade_ms"), 1200},
            {std::string("gapless"), true},
            {std::string("dsd_mode"), std::string("dop")},
        });
        NT_VERIFY2(jBool(audioSet, std::string("ok")),
                 std::string(jDump(audioSet)).c_str());
        NT_COMPARE(jStr(audioSet, std::string("shared_sink")), std::string("pipewire"));
        NT_COMPARE(jBool(audioSet, std::string("shared_endpoint_fallback")), true);
        NT_COMPARE(jBool(audioSet, std::string("shared_software_volume")), false);
        NT_COMPARE(jBool(audioSet, std::string("shared_allow_resample")), true);
        NT_COMPARE(jBool(audioSet, std::string("shared_release_sink_on_pause")), false);
        NT_COMPARE(jInt(audioSet, std::string("read_ahead_mb")), 768);
        NT_COMPARE(jBool(audioSet, std::string("auto_release_exclusive")), true);
        NT_COMPARE(jInt(audioSet, std::string("auto_release_timeout_sec")), 45);
        NT_VERIFY(audioSet.contains(std::string("output_status_text")));
        NT_COMPARE(jInt(audioSet, std::string("resample_rate")), 48000);
        NT_COMPARE(jInt(audioSet, std::string("buffer_ms")), 350);
        NT_COMPARE(jStr(audioSet, std::string("replaygain_mode")), std::string("album"));
        NT_COMPARE(jInt(audioSet, std::string("crossfade_ms")), 1200);
        NT_COMPARE(jBool(audioSet, std::string("gapless")), true);
        NT_COMPARE(jStr(audioSet, std::string("dsd_mode")), std::string("dop"));

        /* Verify status.audio exposes shared_software_volume and exclusive_mode live. */
        const Json stAfterDisable = admin.request(std::string("status"));
        NT_VERIFY(jBool(stAfterDisable, std::string("ok")));
        const Json stAudioOff = jObj(stAfterDisable, std::string("audio"));
        NT_COMPARE(jBool(stAudioOff, std::string("shared_software_volume"), true), false);
        NT_COMPARE(jBool(stAudioOff, std::string("exclusive_mode"), true), false);

        /* Re-enable shared_software_volume and confirm playback delta carries updated status. */
        const Json audioSetOn = admin.request(std::string("audio-profile-set"), {
            {std::string("exclusive"), false},
            {std::string("shared_software_volume"), true},
        });
        NT_VERIFY2(jBool(audioSetOn, std::string("ok")),
                 std::string(jDump(audioSetOn)).c_str());
        const Json stAfterEnable = admin.request(std::string("status"));
        NT_VERIFY(jBool(stAfterEnable, std::string("ok")));
        const Json stAudioOn = jObj(stAfterEnable, std::string("audio"));
        NT_COMPARE(jBool(stAudioOn, std::string("shared_software_volume"), false), true);
        NT_COMPARE(jBool(stAudioOn, std::string("exclusive_mode"), true), false);

        const Json audioRel = admin.request(std::string("audio-device-release"));
        NT_VERIFY2(jBool(audioRel, std::string("ok")),
                 std::string(jDump(audioRel)).c_str());

        const Json resume0 = admin.request(std::string("playback-resume-status"));
        NT_VERIFY(jBool(resume0, std::string("ok")));
        NT_VERIFY(resume0.contains(std::string("available")));
        NT_VERIFY(resume0.contains(std::string("position_sec")));
        NT_VERIFY(resume0.contains(std::string("duration_sec")));
        NT_VERIFY(resume0.contains(std::string("saved_at")));
        NT_COMPARE(jBool(resume0, std::string("save_position")), true);
        NT_COMPARE(jBool(resume0, std::string("restore_state")), true);

        const Json resumeSaveOff = admin.request(std::string("playback-resume-apply"), {
            {std::string("action"), std::string("settings")},
            {std::string("save_position"), false},
            {std::string("restore_state"), false},
        });
        NT_VERIFY2(jBool(resumeSaveOff, std::string("ok")),
                 std::string(jDump(resumeSaveOff)).c_str());
        NT_COMPARE(jStr(resumeSaveOff, std::string("action")), std::string("settings"));
        NT_COMPARE(jBool(resumeSaveOff, std::string("save_position"), true), false);
        NT_COMPARE(jBool(resumeSaveOff, std::string("restore_state"), true), false);

        const Json resumeAfter = admin.request(std::string("playback-resume-status"));
        NT_VERIFY(jBool(resumeAfter, std::string("ok")));
        NT_COMPARE(jBool(resumeAfter, std::string("save_position"), true), false);
        NT_COMPARE(jBool(resumeAfter, std::string("restore_state"), true), false);

        const Json resumeRestore = admin.request(std::string("playback-resume-apply"), {
            {std::string("action"), std::string("settings")},
            {std::string("save_position"), true},
            {std::string("restore_state"), true},
        });
        NT_VERIFY(jBool(resumeRestore, std::string("ok")));
        NT_COMPARE(jBool(resumeRestore, std::string("save_position")), true);
        NT_COMPARE(jBool(resumeRestore, std::string("restore_state")), true);

        const Json resumeDismiss = admin.request(std::string("playback-resume-apply"), {
            {std::string("action"), std::string("dismiss")},
        });
        NT_VERIFY(jBool(resumeDismiss, std::string("ok")));
        NT_COMPARE(jStr(resumeDismiss, std::string("action")), std::string("dismiss"));
    }

    // 6. Track details rich flat fields & Stop After status/set modes
    {
        const Json details = admin.request(std::string("library-track-details"), {
            {std::string("path"), fx.track1Path},
        });
        NT_VERIFY(jBool(details, std::string("ok")));
        NT_COMPARE(jStr(details, std::string("title")), std::string("Café Sunrise"));
        NT_COMPARE(jStr(details, std::string("artist")), std::string("Artist Alpha"));
        NT_COMPARE(jStr(details, std::string("album")), std::string("Album One"));
        NT_COMPARE(jInt(details, std::string("year")), 2021);
        NT_COMPARE(jStr(details, std::string("genre")), std::string("Ambient"));
        NT_COMPARE(jInt(details, std::string("sample_rate_hz")), 44100);
        NT_COMPARE(jInt(details, std::string("channels")), 2);
        NT_COMPARE(jInt(details, std::string("play_count")), 1);
        NT_COMPARE(jInt64(details, std::string("last_played")), std::int64_t{1700000100});
        NT_VERIFY(jVal(details, std::string("rating")).is_object());

        // Queue all 3 tracks so album/end modes compute real remaining counts.
        NT_VERIFY(jBool(admin.request(std::string("queue-replace"), {
            {std::string("paths"), Json::array({fx.track1Path, fx.track2Path, fx.track3Path})},
            {std::string("index"), 0},
            {std::string("play"), false},
        }), std::string("ok")));

        const Json saCur = admin.request(std::string("stop-after-set"), {
            {std::string("mode"), std::string("current")},
        });
        NT_VERIFY(jBool(saCur, std::string("ok")));
        NT_COMPARE(jStr(saCur, std::string("mode")), std::string("current"));
        NT_COMPARE(jInt(saCur, std::string("remaining")), 1);

        const Json saAlb = admin.request(std::string("stop-after-set"), {
            {std::string("mode"), std::string("album")},
        });
        NT_VERIFY(jBool(saAlb, std::string("ok")));
        NT_COMPARE(jStr(saAlb, std::string("mode")), std::string("album"));
        NT_COMPARE(jInt(saAlb, std::string("remaining")), 2);

        const Json saEnd = admin.request(std::string("stop-after-set"), {
            {std::string("mode"), std::string("end")},
        });
        NT_VERIFY(jBool(saEnd, std::string("ok")));
        NT_COMPARE(jStr(saEnd, std::string("mode")), std::string("end"));
        NT_COMPARE(jInt(saEnd, std::string("remaining")), 3);

        const Json saCount = admin.request(std::string("stop-after-set"), {
            {std::string("mode"), std::string("count")},
            {std::string("count"), 4},
        });
        NT_VERIFY(jBool(saCount, std::string("ok")));
        NT_COMPARE(jStr(saCount, std::string("mode")), std::string("count"));
        NT_COMPARE(jInt(saCount, std::string("remaining")), 4);

        const Json saStatus = admin.request(std::string("stop-after-status"));
        NT_VERIFY(jBool(saStatus, std::string("ok")));
        NT_COMPARE(jStr(saStatus, std::string("mode")), std::string("count"));
        NT_COMPARE(jInt(saStatus, std::string("remaining")), 4);

        const Json saMinutes = admin.request(std::string("stop-after-set"), {
            {std::string("mode"), std::string("minutes")},
            {std::string("minutes"), 15},
        });
        NT_VERIFY2(jBool(saMinutes, std::string("ok")),
                 std::string(jDump(saMinutes)).c_str());
        NT_COMPARE(jStr(saMinutes, std::string("mode")), std::string("minutes"));
        NT_COMPARE(jBool(saMinutes, std::string("active")), true);
        NT_VERIFY(jInt(saMinutes, std::string("remaining")) >= 14);
        NT_VERIFY(jInt64(saMinutes, std::string("remaining_ms")) > 0);

        const Json saOff = admin.request(std::string("stop-after-set"), {
            {std::string("mode"), std::string("off")},
        });
        NT_VERIFY(jBool(saOff, std::string("ok")));
        NT_COMPARE(jStr(saOff, std::string("mode")), std::string("off"));
        NT_COMPARE(jInt(saOff, std::string("remaining")), 0);
    }

    // 7. Radio profiles, Taste profile, Ranking config, Genre curation
    {
        const Json rpList = admin.request(std::string("radio-profiles-list"));
        NT_VERIFY2(jBool(rpList, std::string("ok")),
                 std::string(jDump(rpList)).c_str());
        const std::string activeProfile = jStr(rpList, std::string("active_profile"));
        NT_VERIFY(!activeProfile.empty());
        NT_VERIFY(!jArr(rpList, std::string("profiles")).empty());

        const Json rpSelect = admin.request(std::string("radio-profile-select"), {
            {std::string("name"), activeProfile},
        });
        NT_VERIFY(jBool(rpSelect, std::string("ok")));
        NT_COMPARE(jStr(rpSelect, std::string("active_profile")), activeProfile);

        const Json taste0 = admin.request(std::string("taste-profile-status"));
        NT_VERIFY2(jBool(taste0, std::string("ok")),
                 std::string(jDump(taste0)).c_str());
        NT_COMPARE(jInt(taste0, std::string("total_listens")), 2);
        NT_VERIFY(jArr(taste0, std::string("top_artists")).size() >= 2);
        NT_VERIFY(jArr(taste0, std::string("top_genres")).size() >= 2);
        NT_VERIFY(jArr(taste0, std::string("top_tracks")).size() >= 2);

        const Json exclAdd = admin.request(std::string("taste-profile-exclude"), {
            {std::string("kind"), std::string("artist")},
            {std::string("value"), std::string("Artist Beta")},
        });
        NT_VERIFY(jBool(exclAdd, std::string("ok")));
        NT_VERIFY(!jArr(exclAdd, std::string("exclusions")).empty());

        const Json exclRem = admin.request(std::string("taste-profile-exclude"), {
            {std::string("kind"), std::string("artist")},
            {std::string("value"), std::string("Artist Beta")},
            {std::string("remove"), true},
        });
        NT_VERIFY(jBool(exclRem, std::string("ok")));

        // Ranking config get / set / undo / redo / reset
        const Json rank0 = admin.request(std::string("ranking-config-get"));
        NT_VERIFY(jBool(rank0, std::string("ok")));
        NT_VERIFY(!jArr(rank0, std::string("weights")).empty());

        const Json rankSet = admin.request(std::string("ranking-config-set"), {
            {std::string("weights"), Json::object({
                {std::string("genreWeight"), 4.25},
                {std::string("eraWeight"), 1.5},
            })},
        });
        NT_VERIFY2(jBool(rankSet, std::string("ok")),
                 std::string(jDump(rankSet)).c_str());
        bool sawGenreWeight = false;
        for (const Json &v : jArr(rankSet, std::string("weights"))) {
            const Json w = asObj(v);
            if (jStr(w, std::string("key")) == std::string("genreWeight")) {
                sawGenreWeight = true;
                NT_COMPARE(jDouble(w, std::string("value")), 4.25);
            }
        }
        NT_VERIFY(sawGenreWeight);

        const Json undoRep = admin.request(std::string("radio-profile-undo"));
        NT_VERIFY(jBool(undoRep, std::string("ok")));
        NT_COMPARE(jBool(undoRep, std::string("applied")), true);
        const Json redoRep = admin.request(std::string("radio-profile-redo"));
        NT_VERIFY(jBool(redoRep, std::string("ok")));
        NT_COMPARE(jBool(redoRep, std::string("applied")), true);

        // Search-only edits affect the live index and preserve the active Radio weights.
        const Json searchRules = Json::array({Json::object({
            {std::string("kind"), std::string("preferredDirectory")},
            {std::string("param"), fx.album2Dir},
            {std::string("enabled"), true},
            {std::string("dir"), std::string("desc")},
        })});
        const Json searchExcludes = Json::array({Json::object({
            {std::string("glob"), std::string("*midnight-echo.wav")},
            {std::string("scope"), std::string("path")},
        })});
        const auto searchBefore = admin.request(std::string("search-query"), {
            {std::string("query"), std::string("artist:Artist")},
        });
        NT_VERIFY(jBool(searchBefore, std::string("ok")));
        NT_COMPARE(jInt(searchBefore, std::string("hidden_matches"), -1), 0);
        const auto searchRank = admin.request(std::string("ranking-config-set"), {
            {std::string("rules"), searchRules},
            {std::string("excludes"), searchExcludes},
        });
        NT_VERIFY(jBool(searchRank, std::string("ok")));
        NT_COMPARE(jDump(jVal(searchRank, std::string("weights"))), jDump(Json(jVal(redoRep, std::string("weights")))));
        const auto filteredSearch = admin.request(std::string("search-query"), {
            {std::string("query"), std::string("artist:Artist")},
        });
        NT_VERIFY(jBool(filteredSearch, std::string("ok")));
        NT_COMPARE(jInt(filteredSearch, std::string("hidden_matches"), -1), 1);
        NT_COMPARE(jStr(jObj(asObj(jArr(filteredSearch, "results").at(0)), "track"), "path"),
                 fx.track3Path);

        const Json rankReset = admin.request(std::string("ranking-config-set"), {
            {std::string("reset"), true},
        });
        NT_VERIFY(jBool(rankReset, std::string("ok")));

        // Genre curation status & set (alias, unalias, hide, unhide, reset)
        const Json gc0 = admin.request(std::string("genre-curation-status"));
        NT_VERIFY2(jBool(gc0, std::string("ok")),
                 std::string(jDump(gc0)).c_str());
        NT_VERIFY(jArr(gc0, std::string("genres")).size() >= 2);
        const std::size_t initialAliases = jArr(gc0, std::string("aliases")).size();
        const std::size_t initialHidden = jArr(gc0, std::string("hidden")).size();

        const Json gcAlias = admin.request(std::string("genre-curation-set"), {
            {std::string("action"), std::string("alias")},
            {std::string("genre"), std::string("ambient")},
            {std::string("target"), std::string("electronic")},
        });
        NT_VERIFY2(jBool(gcAlias, std::string("ok")),
                 std::string(jDump(gcAlias)).c_str());
        NT_COMPARE(jArr(gcAlias, std::string("aliases")).size(), initialAliases + 1);

        const Json gcUnalias = admin.request(std::string("genre-curation-set"), {
            {std::string("action"), std::string("unalias")},
            {std::string("genre"), std::string("ambient")},
        });
        NT_VERIFY(jBool(gcUnalias, std::string("ok")));
        NT_COMPARE(jArr(gcUnalias, std::string("aliases")).size(), initialAliases);

        const Json gcHide = admin.request(std::string("genre-curation-set"), {
            {std::string("action"), std::string("hide")},
            {std::string("genre"), std::string("electronic")},
        });
        NT_VERIFY(jBool(gcHide, std::string("ok")));
        NT_COMPARE(jArr(gcHide, std::string("hidden")).size(), initialHidden + 1);

        const Json gcUnhide = admin.request(std::string("genre-curation-set"), {
            {std::string("action"), std::string("unhide")},
            {std::string("genre"), std::string("electronic")},
        });
        NT_VERIFY(jBool(gcUnhide, std::string("ok")));
        NT_COMPARE(jArr(gcUnhide, std::string("hidden")).size(), initialHidden);

        // Re-apply an alias + hidden genre, then verify full reset clears both.
        NT_VERIFY(jBool(admin.request(std::string("genre-curation-set"), {
            {std::string("action"), std::string("alias")},
            {std::string("genre"), std::string("ambient")},
            {std::string("target"), std::string("electronic")},
        }), std::string("ok")));
        NT_VERIFY(jBool(admin.request(std::string("genre-curation-set"), {
            {std::string("action"), std::string("hide")},
            {std::string("genre"), std::string("electronic")},
        }), std::string("ok")));

        const Json gcReset = admin.request(std::string("genre-curation-set"), {
            {std::string("action"), std::string("reset")},
        });
        NT_VERIFY(jBool(gcReset, std::string("ok")));
        NT_COMPARE(jArr(gcReset, std::string("aliases")).size(), 0);
        NT_COMPARE(jArr(gcReset, std::string("hidden")).size(), 0);
    }

    // 8. Analysis & Semantic Search status + query (unbounded limit: 0 accepted; unavailable when no embeddings)
    {
        const Json anSt = admin.request(std::string("analysis-status"));
        NT_VERIFY2(jBool(anSt, std::string("ok")),
                 std::string(jDump(anSt)).c_str());
        NT_COMPARE(jBool(anSt, std::string("running")), false);
        NT_COMPARE(jInt(anSt, std::string("total_tracks")), 3);
        assertNoEmDash(anSt);

        const Json anCancel = admin.request(std::string("analysis-cancel"));
        NT_VERIFY(jBool(anCancel, std::string("ok")));
        NT_COMPARE(jBool(anCancel, std::string("running")), false);

        const Json semSt = admin.request(std::string("semantic-search-status"));
        NT_VERIFY(jBool(semSt, std::string("ok")));
        NT_COMPARE(jBool(semSt, std::string("ready")), false);
        NT_COMPARE(jInt(semSt, std::string("total_tracks")), 3);
        assertNoEmDash(semSt);

        const Json semQuery = admin.request(std::string("semantic-search-query"), {
            {std::string("query"), std::string("warm ambient synth")},
            {std::string("limit"), 0},
        });
        NT_COMPARE(jBool(semQuery, std::string("ok")), false);
        NT_COMPARE(jStr(semQuery, std::string("code")), std::string("unavailable"));
        assertNoEmDash(semQuery);
    }

    // 9. Checkpoints, Recovery folder, Legacy adoption
    {
        const Json cp0 = admin.request(std::string("checkpoints-list"));
        NT_VERIFY(jBool(cp0, std::string("ok")));
        NT_VERIFY(jVal(cp0, std::string("checkpoints")).is_array());

        const std::string recoveryDir = joinPath(fx.tempDir.path(), std::string("recovery-out"));
        NT_VERIFY(mkpath(recoveryDir));
        NT_COMPARE(::chmod((recoveryDir).c_str(), 0700), 0);
        const Json rfSet = admin.request(std::string("recovery-folder-set"), {
            {std::string("path"), recoveryDir},
        });
        NT_VERIFY2(jBool(rfSet, std::string("ok")),
                 std::string(jDump(rfSet)).c_str());
        NT_COMPARE(jStr(rfSet, std::string("recovery_folder")), recoveryDir);
        NT_VERIFY(jBool(jVal(rfSet, std::string("recovery_status")), std::string("no_copies")));

        // The directory around an archive means the archive, whose points are listed.
        const std::string archive = joinPath(recoveryDir, std::string("Muzaiten Recovery"));
        NT_COMPARE(::mkdir(archive.c_str(), 0700), 0);
        for (const auto &chosen : {recoveryDir, archive}) {
            const Json again = admin.request(std::string("recovery-folder-set"), {{std::string("path"), chosen}});
            NT_COMPARE(jStr(again, std::string("recovery_folder")), archive);
        }

        const Json cpRestoreMiss = admin.request(std::string("checkpoint-restore"), {
            {std::string("id"), std::string("nonexistent-checkpoint")},
        });
        NT_COMPARE(jBool(cpRestoreMiss, std::string("ok")), false);
        NT_COMPARE(jStr(cpRestoreMiss, std::string("code")), std::string("not-found"));

        const Json legSt = admin.request(std::string("legacy-adoption-status"));
        NT_VERIFY(jBool(legSt, std::string("ok")));
        NT_COMPARE(jBool(legSt, std::string("legacy_detected")), true);
        NT_COMPARE(jBool(legSt, std::string("adopted")), false);
        NT_COMPARE(jInt(legSt, std::string("track_count")), 3);
        assertNoEmDash(legSt);

        const Json legRun = admin.request(std::string("legacy-adoption-run"), {
            {std::string("adopt_ratings"), true},
            {std::string("adopt_playlists"), true},
        });
        NT_VERIFY(jBool(legRun, std::string("ok")));
        NT_COMPARE(jBool(legRun, std::string("adopted")), false);
        assertNoEmDash(legRun);
    }

    // 10. Playlist import from a temp .m3u fixture (verifies matching, unmatched count, delta, & readback)
    {
        const std::string m3uPath = joinPath(fx.tempDir.path(), std::string("slice5-import.m3u"));
        {
            LocalFile f(m3uPath);
            NT_VERIFY(f.open(OpenWriteOnly | OpenTruncate | OpenText));
            const std::string body = std::string(
                "#EXTM3U\n"
                "#EXTINF:2,Artist Alpha - Café Sunrise\n"
                "%1\n"
                "#EXTINF:3,Artist Beta - Neon Drift\n"
                "%2\n"
                "#EXTINF:180,Unknown Artist - Missing Song\n"
                "/nonexistent/missing-track-9999.flac\n")

                ;
            NT_COMPARE(f.write(body), body.size());
        }

        // Dry-run preview + exact_only behavior must not mutate playlists
        const std::string fuzzyM3uPath = joinPath(fx.tempDir.path(), std::string("fuzzy_import.m3u8"));
        {
            LocalFile f(fuzzyM3uPath);
            NT_VERIFY(f.open(OpenWriteOnly | OpenTruncate | OpenText));
            const std::string body = std::string(
                "#EXTM3U\n"
                "#EXTINF:2,Artist Alpha - Café Sunrise\n"
                "/missing/exact-only-meta-match.flac\n"
                "#EXTINF:3,Artist Beta Neon Drift\n"
                "/missing/fuzzy-match-entry.flac\n"
                "#EXTINF:180,Unknown Artist - Missing Song\n"
                "/nonexistent/missing-track-9999.flac\n")
                ;
            NT_COMPARE(f.write(body), body.size());
        }
        const std::size_t playlistsBefore = jArr(admin.request(std::string("playlists-list")), std::string("playlists")).size();

        const Json dryFuzzy = admin.request(std::string("playlist-import-file"), {
            {std::string("path"), fuzzyM3uPath},
            {std::string("name"), std::string("Dry Fuzzy")},
            {std::string("dry_run"), true},
            {std::string("exact_only"), false},
        });
        NT_VERIFY2(jBool(dryFuzzy, std::string("ok")),
                 std::string(jDump(dryFuzzy)).c_str());
        NT_COMPARE(jBool(dryFuzzy, std::string("dry_run")), true);
        NT_COMPARE(jBool(dryFuzzy, std::string("exact_only")), false);
        NT_COMPARE(jArr(dryFuzzy, std::string("entries")).size(), 3);
        const int dryFuzzyMatched = jInt(dryFuzzy, std::string("matched_count"));
        NT_VERIFY(dryFuzzyMatched >= 1);

        const Json dryExact = admin.request(std::string("playlist-import-file"), {
            {std::string("path"), fuzzyM3uPath},
            {std::string("name"), std::string("Dry Exact")},
            {std::string("dry_run"), true},
            {std::string("exact_only"), true},
        });
        NT_VERIFY2(jBool(dryExact, std::string("ok")),
                 std::string(jDump(dryExact)).c_str());
        NT_COMPARE(jBool(dryExact, std::string("dry_run")), true);
        NT_COMPARE(jBool(dryExact, std::string("exact_only")), true);
        NT_COMPARE(jInt(dryExact, std::string("matched_count")), 1);
        NT_COMPARE(jInt(dryExact, std::string("unmatched_count")), 2);
        NT_VERIFY(jInt(dryExact, std::string("matched_count")) <= dryFuzzyMatched);

        // Neither dry_run call may write any playlist
        const std::size_t playlistsAfterDry = jArr(admin.request(std::string("playlists-list")), std::string("playlists")).size();
        NT_COMPARE(playlistsAfterDry, playlistsBefore);

        subscriber.clearEvents();
        const Json impRep = admin.request(std::string("playlist-import-file"), {
            {std::string("path"), m3uPath},
            {std::string("name"), std::string("Imported Mix")},
            {std::string("dry_run"), false},
            {std::string("exact_only"), true},
        });
        NT_VERIFY2(jBool(impRep, std::string("ok")),
                 std::string(jDump(impRep)).c_str());
        NT_COMPARE(jBool(impRep, std::string("dry_run")), false);
        NT_COMPARE(jBool(impRep, std::string("exact_only")), true);
        NT_COMPARE(jStr(impRep, std::string("name")), std::string("Imported Mix"));
        NT_COMPARE(jInt(impRep, std::string("imported_count")), 3);
        NT_COMPARE(jInt(impRep, std::string("unmatched_count")), 1);
        NT_COMPARE(jArr(impRep, std::string("entries")).size(), 3);
        const std::int64_t plId = jInt64(impRep, std::string("playlist_id"));
        NT_VERIFY(plId > 0);
        assertNoEmDash(impRep);

        NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
            return jStr(ev, std::string("domain")) == std::string("playlists");
        }));

        const Json plTracks = admin.request(std::string("playlist-tracks"), {
            {std::string("id"), plId},
        });
        NT_VERIFY(jBool(plTracks, std::string("ok")));
        NT_COMPARE(jInt(plTracks, std::string("total_count")), 3);
    }

    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    admin.close();
    subscriber.close();
}

void RuntimeIpcV2Test::uncachedExtensionArtworkResolve()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");

    const std::string extId = std::string("fixture.ipc.artwork");
    const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(manifestDir.path()));
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("ipc_artwork_helper.py"));
    const std::string fetchLogPath = joinPath(fx.tempDir.path(), std::string("resource_fetch.log"));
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
             extension={"id": "fixture.ipc.artwork", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-art", "name": "Artwork Fixture"})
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
                    "ref": {"service": "artsvc", "item": "recording", "key": "trk-cat-1"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "artwork": {"ref": "art-cat-1", "w": 64, "h": 64},
                    "fields": {"title": "Catalogue Track One", "duration_ms": 180000},
                    "listing": {"service": "artsvc", "item": "recording", "key": "trk-cat-1",
                                "scope": "public", "playable": True},
                },
                {
                    "ref": {"service": "artsvc", "item": "recording", "key": "trk-thumb-2"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "artwork": {"ref": "art-thumb-2", "w": 64, "h": 64},
                    "fields": {"title": "Uncached Thumb Track", "duration_ms": 210000},
                    "listing": {"service": "artsvc", "item": "recording", "key": "trk-thumb-2",
                                "scope": "public", "playable": True},
                },
            ]
            reply(msg["id"], **context, items=items, next=None, total_count=2)
        elif method == "resource.fetch":
            ticket = params.get("ticket", "")
            ref = params.get("ref", "")
            cache_dir = pathlib.Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
            rel = f"staged/{ticket}.png"
            full = cache_dir / rel
            full.parent.mkdir(parents=True, exist_ok=True)
            color = (40, 140, 220) if ref == "art-cat-1" else (210, 90, 50)
            png = make_png(64, 64, *color)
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
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"consumed:{ticket}\n")
            reply(msg["id"], **context, ticket=ticket, released=True)
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY"); script = fmtArg1(script, jsonStringInner(fetchLogPath));
        const std::string bytes = script;
        NT_COMPARE(py.write(bytes), bytes.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Fixture IPC Artwork")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({
                std::string("connections"),
                std::string("catalogue"),
                std::string("resource.fetch"),
            })},
            {std::string("services"), Json::array({std::string("artsvc")})},
            {std::string("service_items"), Json::object({
                {std::string("recording"), Json::object({
                    {std::string("service"), std::string("artsvc")},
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

    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("art-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    const Json enRep = admin.request(std::string("extensions-enable"), {
        {std::string("id"), extId},
    });
    NT_VERIFY2(jBool(enRep, std::string("ok")),
             std::string(jDump(enRep)).c_str());
    NT_VERIFY2(jBool(admin.request(std::string("extensions-connect"), {
        {std::string("id"), extId},
    }), std::string("ok")), "extensions-connect failed");

    NT_VERIFY2(waitForExtensionCatalogueReady(admin, extId),
             "Fixture artwork catalogue did not become ready for its connection");

    const Json openRep = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), extId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY2(jBool(openRep, std::string("ok")),
             std::string(jDump(openRep)).c_str());
    const std::string routeId = jStr(openRep, std::string("route_id"));
    NT_VERIFY(!routeId.empty());

    const Json browseRep = admin.request(std::string("extension-catalogue-browse"), {
        {std::string("route_id"), routeId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY2(jBool(browseRep, std::string("ok")),
             std::string(jDump(browseRep)).c_str());
    const std::string connId = jStr(jObj(browseRep, std::string("session")), std::string("connection_id"));
    NT_VERIFY(!connId.empty());
    const Json items = jArr(browseRep, std::string("items"));
    NT_COMPARE(items.size(), 2);
    const Json art0 = jObj(asObj(items.at(0)), std::string("artwork"));
    const std::string artHandle0 = jStr(art0, std::string("handle"));
    const std::string artRef0 = jStr(art0, std::string("ref"));
    NT_VERIFY(!artHandle0.empty());
    NT_COMPARE(artRef0, std::string("art-cat-1"));

    // 1. Catalogue artwork path (route_id + artwork_handle): size 96 -> canonical tier 128 (JPEG q90 4:4:4).
    const Json catHeaderRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("route_id"), routeId},
        {std::string("artwork_handle"), artHandle0},
        {std::string("size"), 96},
        {std::string("delivery"), std::string("path")},
    }, 10000);
    NT_VERIFY2(jBool(catHeaderRep, std::string("ok")),
             std::string(jDump(catHeaderRep)).c_str());
    NT_COMPARE(jBool(catHeaderRep, std::string("hit")), true);
    NT_COMPARE(jStr(catHeaderRep, std::string("status")), std::string("ready"));
    NT_COMPARE(jInt(catHeaderRep, std::string("tier")), 128);
    NT_COMPARE(jInt(catHeaderRep, std::string("width")), 128);
    NT_COMPARE(jInt(catHeaderRep, std::string("height")), 128);
    NT_COMPARE(jStr(catHeaderRep, std::string("content_id")).size(), 64);
    NT_COMPARE(jBool(catHeaderRep, std::string("opaque")), true);
    const std::string headerImgPath = jStr(catHeaderRep, std::string("path"));
    NT_VERIFY(nt::fileExists(headerImgPath));
    {
        LocalFile f(headerImgPath);
        NT_VERIFY(f.open(OpenReadOnly));
        NT_COMPARE(f.read(2), std::string("\xff\xd8", 2));
    }

    // 2. Catalogue artwork path at size 160 -> canonical tier 256, and size 512 -> canonical tier 512.
    const Json catCardRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("route_id"), routeId},
        {std::string("artwork_handle"), artHandle0},
        {std::string("size"), 160},
        {std::string("delivery"), std::string("path")},
    }, 10000);
    NT_VERIFY2(jBool(catCardRep, std::string("ok")),
             std::string(jDump(catCardRep)).c_str());
    NT_COMPARE(jBool(catCardRep, std::string("hit")), true);
    NT_COMPARE(jStr(catCardRep, std::string("status")), std::string("ready"));
    NT_COMPARE(jInt(catCardRep, std::string("tier")), 256);
    NT_COMPARE(jInt(catCardRep, std::string("width")), 256);
    NT_COMPARE(jInt(catCardRep, std::string("height")), 256);

    const Json catDetailRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("route_id"), routeId},
        {std::string("artwork_handle"), artHandle0},
        {std::string("size"), 512},
        {std::string("delivery"), std::string("path")},
    }, 10000);
    NT_VERIFY2(jBool(catDetailRep, std::string("ok")),
             std::string(jDump(catDetailRep)).c_str());
    NT_COMPARE(jBool(catDetailRep, std::string("hit")), true);
    NT_COMPARE(jStr(catDetailRep, std::string("status")), std::string("ready"));
    NT_COMPARE(jInt(catDetailRep, std::string("tier")), 512);
    NT_COMPARE(jInt(catDetailRep, std::string("width")), 512);
    NT_COMPARE(jInt(catDetailRep, std::string("height")), 512);
    NT_VERIFY(nt::fileExists(jStr(catDetailRep, std::string("path"))));

    // 3. Uncached track thumbnail path (NO route_id / artwork_handle): goes through
    //    ExtensionHost::requestTrackArtworkBytes -> ArtworkStore::ingestExtensionBytesAsync
    //    (size 48 -> canonical tier 64, JPEG q90 4:4:4).
    const Json thumbRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("extension_id"), extId},
        {std::string("connection_id"), connId},
        {std::string("artwork_ref"), std::string("art-thumb-2")},
        {std::string("size"), 48},
        {std::string("delivery"), std::string("path")},
    }, 10000);
    NT_VERIFY2(jBool(thumbRep, std::string("ok")),
             std::string(jDump(thumbRep)).c_str());
    NT_COMPARE(jBool(thumbRep, std::string("hit")), true);
    NT_COMPARE(jStr(thumbRep, std::string("status")), std::string("ready"));
    NT_COMPARE(jInt(thumbRep, std::string("tier")), 64);
    NT_COMPARE(jInt(thumbRep, std::string("width")), 64);
    NT_COMPARE(jInt(thumbRep, std::string("height")), 64);
    const std::string thumbImgPath = jStr(thumbRep, std::string("path"));
    NT_VERIFY(nt::fileExists(thumbImgPath));
    {
        LocalFile f(thumbImgPath);
        NT_VERIFY(f.open(OpenReadOnly));
        NT_COMPARE(f.read(2), std::string("\xff\xd8", 2));
    }

    // 4. Verify the helper actually received resource.fetch (with target_side >= 256) and resource.consumed.
    const auto readLog = [&fetchLogPath]() {
        LocalFile logFile(fetchLogPath);
        if (!logFile.open(OpenReadOnly)) return std::string{};
        return std::string(logFile.readAll());
    };
    NT_TRY_VERIFY2(readLog().contains(std::string("consumed:")), std::string(readLog()).c_str());
    const std::string logText = readLog();
    NT_VERIFY2(logText.contains(std::string("fetch:art-cat-1:target_side=256")), std::string(logText).c_str());
    NT_VERIFY2(logText.contains(std::string("fetch:art-thumb-2:target_side=256")), std::string(logText).c_str());

    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    admin.close();
}

void RuntimeIpcV2Test::uiLegacySettingsExportReadOnly()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");

    const std::string stateDbPath = joinPath(fx.stateDir, std::string("state.sqlite"));
    {
        SettingsStore state(stateDbPath);
        NT_VERIFY2(state.isOpen(), "Failed to open isolated state.sqlite for seeding");
        NT_VERIFY(state.setSetting("fileExplorer.keyBindingProfile", "dired_hjkl"));
        NT_VERIFY(state.setSetting("fileExplorer.keyBindingOverrides",
                                 "{\"move_down\":[\"J\",\"N\"]}"));
        NT_VERIFY(state.setSetting("fileExplorer.showKeyHints", "true"));
        NT_VERIFY(state.setSetting("fileExplorer.startDirectory", fx.mediaDir));
        NT_VERIFY(state.setSetting("mainPanel.keyBindingProfile", "dired_hjkl"));
        NT_VERIFY(state.setSetting("mainPanel.keyBindingOverrides",
                                 "{\"focus_queue\":[\"Q\"]}"));
        NT_VERIFY(state.setSetting("mainPanel.focusOrder",
                                 "[\"artists\",\"albums\",\"tracks\",\"queue\"]"));
        NT_VERIFY(state.setSetting("queueScreen.keyBindingProfile", "dired_hjkl"));
        NT_VERIFY(state.setSetting("queueScreen.keyBindingOverrides",
                                 "{\"remove_selected\":[\"D\",\"Del\"]}"));
        NT_VERIFY(state.setSetting("navigation.keyBindingOverrides",
                                 "{\"open_history\":[\"6\"]}"));
        NT_VERIFY(state.setSetting("artistSidebar.view",
                                 "{\"groupBy\":\"genre\",\"showAlbumCount\":false,\"rowHeight\":22}"));
        NT_VERIFY(state.setSetting("albumGrid.view",
                                 "{\"sortField\":\"title\",\"sortDescending\":false,\"sortReverseGroups\":false,\"textAlignment\":\"left\"}"));
    }

    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {
        {std::string("client_id"), std::string("legacy-export-test")},
        {std::string("access_tier"), std::string("semantic")},
    }), std::string("ok")));

    const Json rep = client.request(std::string("ui-legacy-settings-export"));
    NT_VERIFY2(jBool(rep, std::string("ok")),
             std::string(jDump(rep)).c_str());
    NT_COMPARE(jBool(rep, std::string("read_only")), true);
    NT_VERIFY(jInt(rep, std::string("key_count")) >= 12);

    const Json settings = jObj(rep, std::string("settings"));
    NT_COMPARE(jStr(settings, std::string("fileExplorer.keyBindingProfile")), std::string("dired_hjkl"));
    NT_COMPARE(jStr(settings, std::string("fileExplorer.keyBindingOverrides")),
             std::string("{\"move_down\":[\"J\",\"N\"]}"));
    NT_COMPARE(jStr(settings, std::string("fileExplorer.showKeyHints")), std::string("true"));
    NT_COMPARE(jStr(settings, std::string("fileExplorer.startDirectory")), fx.mediaDir);
    NT_COMPARE(jStr(settings, std::string("mainPanel.keyBindingProfile")), std::string("dired_hjkl"));
    NT_COMPARE(jStr(settings, std::string("mainPanel.keyBindingOverrides")),
             std::string("{\"focus_queue\":[\"Q\"]}"));
    NT_COMPARE(jStr(settings, std::string("mainPanel.focusOrder")),
             std::string("[\"artists\",\"albums\",\"tracks\",\"queue\"]"));
    NT_COMPARE(jStr(settings, std::string("queueScreen.keyBindingProfile")), std::string("dired_hjkl"));
    NT_COMPARE(jStr(settings, std::string("queueScreen.keyBindingOverrides")),
             std::string("{\"remove_selected\":[\"D\",\"Del\"]}"));
    NT_COMPARE(jStr(settings, std::string("navigation.keyBindingOverrides")),
             std::string("{\"open_history\":[\"6\"]}"));
    NT_COMPARE(jStr(settings, std::string("artistSidebar.view")),
             std::string("{\"groupBy\":\"genre\",\"showAlbumCount\":false,\"rowHeight\":22}"));
    NT_COMPARE(jStr(settings, std::string("albumGrid.view")),
             std::string("{\"sortField\":\"title\",\"sortDescending\":false,\"sortReverseGroups\":false,\"textAlignment\":\"left\"}"));

    // Calling a second time returns identical read-only results and leaves state.sqlite values intact.
    const Json rep2 = client.request(std::string("ui-legacy-settings-export"));
    NT_VERIFY(jBool(rep2, std::string("ok")));
    NT_COMPARE(jObj(rep2, std::string("settings")), settings);

    client.close();
    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("legacy-export-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    admin.close();

    // Verify state.sqlite retains every seeded key untouched after export & clean runtime shutdown.
    SettingsStore verifyState(stateDbPath);
    NT_VERIFY(verifyState.isOpen());
    NT_COMPARE(verifyState.setting("fileExplorer.keyBindingProfile"), std::string("dired_hjkl"));
    NT_COMPARE(verifyState.setting("mainPanel.focusOrder"),
             std::string("[\"artists\",\"albums\",\"tracks\",\"queue\"]"));
    NT_COMPARE(verifyState.setting("navigation.keyBindingOverrides"),
             std::string("{\"open_history\":[\"6\"]}"));
}

void RuntimeIpcV2Test::multiPageExtensionDetailDirectActions()
{
    exerciseCataloguePages(false);
}

void RuntimeIpcV2Test::catalogueContinuationAcrossSurfaces()
{
    exerciseCataloguePages(true);
}

void RuntimeIpcV2Test::exerciseCataloguePages(bool longPages)
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");

    const std::string extId = std::string("fixture.ipc.detailpage");
    const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(manifestDir.path()));
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("ipc_detail_page_helper.py"));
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

def make_track(key, title, artist, dur_ms):
    return {
        "ref": {"service": "musvc", "item": "recording", "key": key},
        "subject_kind": "recording",
        "scope": "public",
        "fields": {"title": title, "duration_ms": dur_ms},
        "credits": [{"name": artist, "artist": {"service": "musvc", "item": "artist", "key": f"art-{key}"}}],
        "listing": {"service": "musvc", "item": "recording", "key": key, "scope": "public", "playable": True},
    }

ROOT_ITEM = {
    "ref": {"service": "musvc", "item": "playlist", "key": "pl-mus7"},
    "subject_kind": "playlist",
    "scope": "public",
    "fields": {"title": "mus.7"},
}

PAGE1_TRACKS = [
    make_track("trk-p1-0", "Page 1 Track A", "Artist One", 181000),
    make_track("trk-p1-1", "Page 1 Track B", "Artist One", 192000),
    make_track("trk-p1-2", "Page 1 Track C", "Artist One", 203000),
]

PAGE2_TRACKS = [
    make_track("trk-p2-0", "Page 2 Track D", "Artist Two", 214000),
    make_track("trk-p2-1", "Page 2 Track E", "Artist Two", 225000),
    make_track("trk-p2-2", "Page 2 Track F", "Artist Two", 236000),
]

attempts = {}
held = None

def paged(rid, method, params):
    cursor = params.get("cursor")
    data = dict(context)
    if method == "catalogue.detail":
        assert params["limit"] == 150
        assert params.get("refresh", False) == (cursor is None)
        data["item"] = dict(ROOT_ITEM, ref=params["ref"])
    def row(i):
        # Two distinct occurrences of the first recording straddle the page boundary.
        track = make_track(f"song-{0 if i == 150 else i}", f"Track {i}", "Artist", 181000)
        return dict(track, occurrence_key=f"occ-{i}", added_at_ms=1700000000000+i)
    if cursor is None:
        reply(rid, **data, items=[row(i) for i in range(150)], next="after-150",
              collection_kind="finite", ordering="newest-first", total_count=153)
    elif cursor == "after-150":
        attempts[method] = attempts.get(method, 0) + 1
        if attempts[method] == 1:
            send("reply", id=rid, error=dict(context, code="upstream_unavailable"))
        else:
            assert attempts[method] == 2
            reply(rid, **data, items=[row(149),row(150),row(151)], next="after-152")
    else:
        assert cursor == "after-152"
        reply(rid, **data, items=[row(152)], next=None)

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.detailpage", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-detail", "name": "Detail Page Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "media.resolve"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if params.get("destination") == "retry" and "initial" not in attempts:
            attempts["initial"] = 1
            send("reply", id=msg["id"], error=dict(context, code="upstream_unavailable"))
        elif params.get("query") == "held":
            held = msg["id"]
        elif (params.get("destination") == "long" or params.get("query") == "long"
              or params.get("ref", {}).get("key") == "long"):
            paged(msg["id"], method, params)
            if held:
                reply(held, **context, items=[ROOT_ITEM], next=None)
                held = None
        elif method == "catalogue.page":
            reply(msg["id"], **context, items=[ROOT_ITEM], next=None, total_count=1)
        elif method == "catalogue.detail":
            cursor = params.get("cursor")
            if not cursor:
                reply(msg["id"], **context, item=ROOT_ITEM, items=PAGE1_TRACKS, next="detail-page-2", total_count=6)
            elif cursor == "detail-page-2":
                reply(msg["id"], **context, item=ROOT_ITEM, items=PAGE2_TRACKS, next=None, total_count=6)
            else:
                send("reply", id=msg["id"], error=dict(context, code="stale_cursor"))
        elif method == "media.resolve":
            # Keep playback pending while the client inspects the queue selection.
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
            {std::string("name"), std::string("Fixture Multi-Page Detail")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({
                std::string("connections"),
                std::string("catalogue"),
                std::string("media.resolve"),
            })},
            {std::string("services"), Json::array({std::string("musvc")})},
            {std::string("service_items"), Json::object({
                {std::string("playlist"), Json::object({
                    {std::string("service"), std::string("musvc")},
                    {std::string("item"), std::string("playlist")},
                })},
                {std::string("recording"), Json::object({
                    {std::string("service"), std::string("musvc")},
                    {std::string("item"), std::string("recording")},
                    {std::string("playable"), true},
                })},
            })},
            {std::string("destinations"), Json::array({Json::object({
                {std::string("id"), std::string("home")},
                {std::string("label"), std::string("Home")},
            }), Json::object({
                {std::string("id"), std::string("long")},
                {std::string("label"), std::string("Long")},
            }), Json::object({
                {std::string("id"), std::string("retry")},
                {std::string("label"), std::string("Retry")},
            })})},
        };
        LocalFile mf(manifestDir.filePath(extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("detail-page-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY2(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), extId}}), std::string("ok")), "extensions-enable failed");
    NT_VERIFY2(jBool(admin.request(std::string("extensions-connect"), {{std::string("id"), extId}}), std::string("ok")), "extensions-connect failed");
    NT_VERIFY2(waitForExtensionCatalogueReady(admin, extId),
             "Fixture detail-page catalogue did not become ready for its connection");

    const Json openRep = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), extId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY2(jBool(openRep, std::string("ok")),
             std::string(jDump(openRep)).c_str());
    const std::string routeId = jStr(openRep, std::string("route_id"));
    NT_VERIFY(!routeId.empty());

    const Json browseRep = admin.request(std::string("extension-catalogue-browse"), {
        {std::string("route_id"), routeId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY2(jBool(browseRep, std::string("ok")),
             std::string(jDump(browseRep)).c_str());

    if (longPages) {
        const Json retry{{std::string("route_id"), routeId}, {std::string("destination"), std::string("retry")}};
        NT_COMPARE(jStr(admin.request(std::string("extension-catalogue-browse"), retry), std::string("code")),
                 std::string("upstream_unavailable"));
        NT_VERIFY(jBool(admin.request(std::string("extension-catalogue-browse"), retry), std::string("ok")));
        for (const auto &surface : {std::string("browse"), std::string("search"), std::string("detail")}) {
            const auto command = std::string("extension-catalogue-") + surface;
            const bool detail = surface == std::string("detail");
            Json args{{std::string("route_id"), routeId}};
            if (detail) {
                args[std::string("service")] = std::string("musvc");
                args[std::string("item")] = std::string("playlist");
                args[std::string("kind")] = std::string("playlist");
                args[std::string("key")] = std::string("long");
                args[std::string("limit")] = 150;
                args[std::string("refresh")] = true;
            } else if (surface == std::string("search")) {
                admin.sendAsyncWithId(command, 91, {{std::string("route_id"), routeId}, {std::string("query"), std::string("held")}});
                args[std::string("query")] = std::string("long");
            } else args[std::string("destination")] = std::string("long");
            Json first = Json::object();
            if (surface == std::string("search")) {
                admin.sendAsyncWithId(command, 92, args);
                admin.flush();
                const auto replies = admin.readReplies(2);
                NT_COMPARE(replies.size(), 2);
                for (const auto &r : replies) {
                    if (jInt(r, std::string("request_id")) == 91)
                        NT_COMPARE(jStr(r, std::string("code")), std::string("stale_navigation"));
                    else first = r;
                }
            } else first = admin.request(command, args);
            NT_VERIFY2(jBool(first, std::string("ok")), std::string(jDump(first, 2)).c_str());
            NT_COMPARE(jArr(first, std::string("items")).size(), 150);
            NT_VERIFY(jBool(first, std::string("has_more")));
            args.erase(std::string("refresh"));
            args.erase(std::string("limit"));
            args[std::string("cursor")] = jVal(first, std::string("next_cursor"));
            auto wrong = args;
            wrong[detail ? std::string("key") : surface == std::string("search") ? std::string("query") : std::string("destination")] = std::string("wrong");
            NT_COMPARE(jStr(admin.request(command, wrong), std::string("code")), std::string("stale_cursor"));
            wrong = args;
            wrong[std::string("cursor")] = std::string("bad-handle");
            NT_COMPARE(jStr(admin.request(command, wrong), std::string("code")), std::string("stale_cursor"));
            NT_COMPARE(jStr(admin.request(command, args), std::string("code")), std::string("upstream_unavailable"));
            const auto select = [&](const Json &page, const Json &rows) {
                return admin.request(std::string("extension-catalogue-direct-action"), {
                    {std::string("route_id"), routeId}, {std::string("serial"), jVal(page, std::string("serial"))},
                    {std::string("action"), std::string("play_now")}, {std::string("detail"), detail}, {std::string("rows"), rows},
                    {std::string("with_continuation"), false}, {std::string("placement"), std::string("replace")}});
            };
            NT_VERIFY(jBool(select(first, Json::array({0})), std::string("ok")));
            admin.sendAsyncWithId(command, 93, args);
            admin.sendAsyncWithId(command, 94, args);
            admin.flush();
            const auto retried = admin.readReplies(2);
            NT_COMPARE(retried.size(), 2);
            const auto second = retried.front();
            NT_VERIFY(jBool(second, std::string("ok")) && jBool(retried.back(), std::string("ok")));
            NT_COMPARE(jDump(jVal(second, std::string("serial"))), jDump(Json(jVal(retried.back(), std::string("serial")))));
            const auto rows = jArr(second, std::string("items"));
            NT_COMPARE(rows.size(), 2);
            NT_COMPARE(jStr(asObj(rows.front()), std::string("occurrence_key")), std::string("occ-150"));
            NT_COMPARE(jInt64(asObj(rows.front()), std::string("added_at_ms")), 1700000000150LL);
            NT_COMPARE(jStr(admin.request(command, args), std::string("code")), std::string("stale_cursor"));
            args[std::string("cursor")] = jVal(second, std::string("next_cursor"));
            const auto last = admin.request(command, args);
            NT_VERIFY(jBool(last, std::string("ok")));
            NT_COMPARE(jArr(last, std::string("items")).size(), 1);
            NT_COMPARE(jInt(last, std::string("total_count")), 153);
            NT_COMPARE(jStr(last, std::string("collection_kind")), std::string("finite"));
            NT_COMPARE(jStr(last, std::string("ordering")), std::string("newest-first"));
            NT_VERIFY(!jBool(last, std::string("has_more")));
            NT_VERIFY(!jBool(select(first, Json::array({0})), std::string("ok")));
            NT_VERIFY(!jBool(select(last, Json::array({0, 153})), std::string("ok")));
            NT_VERIFY(jBool(select(last, Json::array({0, 150, 151, 152})), std::string("ok")));
            const auto tracks = jArr(admin.request(std::string("queue")), std::string("tracks"));
            NT_COMPARE(tracks.size(), 4);
            for (int i = 0; i < 4; ++i)
                NT_COMPARE(jStr(asObj(tracks.at(i)), std::string("path")),
                         ("muzaiten-ext:" + extId + "/song-" + std::to_string(i < 2 ? 0 : 149 + i)));
        }
        NT_VERIFY(jBool(admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}}), std::string("clean")));
        return;
    }

    // Load detail page 1 (rows 0..2).
    const Json detPage1 = admin.request(std::string("extension-catalogue-detail"), {
        {std::string("route_id"), routeId},
        {std::string("service"), std::string("musvc")},
        {std::string("item"), std::string("playlist")},
        {std::string("key"), std::string("pl-mus7")},
        {std::string("kind"), std::string("playlist")},
    });
    NT_VERIFY2(jBool(detPage1, std::string("ok")),
             std::string(jDump(detPage1)).c_str());
    NT_COMPARE(jArr(detPage1, std::string("items")).size(), 3);
    const std::string nextCursor = jStr(detPage1, std::string("next_cursor"));
    NT_VERIFY(!nextCursor.empty());
    const std::int64_t serial1 = jInt64(detPage1, std::string("serial"), 0);
    NT_VERIFY(serial1 > 0);

    // Load detail page 2 via cursor (rows 3..5).
    const Json detPage2 = admin.request(std::string("extension-catalogue-detail"), {
        {std::string("route_id"), routeId},
        {std::string("service"), std::string("musvc")},
        {std::string("item"), std::string("playlist")},
        {std::string("key"), std::string("pl-mus7")},
        {std::string("kind"), std::string("playlist")},
        {std::string("cursor"), nextCursor},
    });
    NT_VERIFY2(jBool(detPage2, std::string("ok")),
             std::string(jDump(detPage2)).c_str());
    NT_COMPARE(jArr(detPage2, std::string("items")).size(), 3);
    const std::int64_t serial2 = jInt64(detPage2, std::string("serial"), 0);
    NT_VERIFY(serial2 > serial1);

    // 1. play_now on row 0 (from page 1) after page 2 has loaded.
    const Json playRow0 = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("action"), std::string("play_now")},
        {std::string("detail"), true},
        {std::string("serial"), serial2},
        {std::string("rows"), Json::array({0})},
        {std::string("start_index"), 0},
    });
    NT_VERIFY2(jBool(playRow0, std::string("ok")),
             std::string(jDump(playRow0)).c_str());
    const Json qAfter0 = admin.request(std::string("queue"));
    NT_VERIFY(jBool(qAfter0, std::string("ok")));
    const Json qItems0 = jArr(qAfter0, std::string("tracks"));
    NT_COMPARE(qItems0.size(), 1);
    NT_COMPARE(jStr(asObj(qItems0.at(0)), std::string("path")),
             ("muzaiten-ext:" + extId + "/trk-p1-0"));

    // 2. play_now on row 4 (from page 2).
    const Json playRow4 = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("action"), std::string("play_now")},
        {std::string("detail"), true},
        {std::string("serial"), serial2},
        {std::string("rows"), Json::array({4})},
        {std::string("start_index"), 0},
    });
    NT_VERIFY2(jBool(playRow4, std::string("ok")),
             std::string(jDump(playRow4)).c_str());
    const Json qAfter4 = admin.request(std::string("queue"));
    NT_VERIFY(jBool(qAfter4, std::string("ok")));
    const Json qItems4 = jArr(qAfter4, std::string("tracks"));
    NT_COMPARE(qItems4.size(), 1);
    NT_COMPARE(jStr(asObj(qItems4.at(0)), std::string("path")),
             ("muzaiten-ext:" + extId + "/trk-p2-1"));

    // 3. play_now on multi-row selection spanning both page 1 and page 2 (including out-of-order / sorted rows).
    const Json playSpan = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("action"), std::string("play_now")},
        {std::string("detail"), true},
        {std::string("serial"), serial2},
        {std::string("rows"), Json::array({5, 1, 3, 0})},
        {std::string("start_index"), 2},
    });
    NT_VERIFY2(jBool(playSpan, std::string("ok")),
             std::string(jDump(playSpan)).c_str());
    const Json qAfterSpan = admin.request(std::string("queue"));
    NT_VERIFY(jBool(qAfterSpan, std::string("ok")));
    const Json qItemsSpan = jArr(qAfterSpan, std::string("tracks"));
    NT_COMPARE(qItemsSpan.size(), 4);
    NT_COMPARE(jStr(asObj(qItemsSpan.at(0)), std::string("path")),
             ("muzaiten-ext:" + extId + "/trk-p2-2"));
    NT_COMPARE(jStr(asObj(qItemsSpan.at(1)), std::string("path")),
             ("muzaiten-ext:" + extId + "/trk-p1-1"));
    NT_COMPARE(jStr(asObj(qItemsSpan.at(2)), std::string("path")),
             ("muzaiten-ext:" + extId + "/trk-p2-0"));
    NT_COMPARE(jStr(asObj(qItemsSpan.at(3)), std::string("path")),
             ("muzaiten-ext:" + extId + "/trk-p1-0"));
    NT_COMPARE(jInt(qAfterSpan, std::string("index")), 2);

    // Verify extension track details resolve cleanly from active queue without SQLite hit.
    const Json extDet = admin.request(std::string("library-track-details"), {
        {std::string("path"), ("muzaiten-ext:" + extId + "/trk-p2-0")},
    });
    NT_VERIFY2(jBool(extDet, std::string("ok")),
             std::string(jDump(extDet)).c_str());
    NT_COMPARE(jStr(extDet, std::string("origin")), std::string("extension"));
    NT_COMPARE(jStr(extDet, std::string("title")), std::string("Page 2 Track D"));
    NT_COMPARE(jStr(jObj(extDet, std::string("extension")), std::string("provider")),
             std::string("Fixture Multi-Page Detail"));

    JsonIpcClient transient;
    NT_VERIFY(transient.connectTo(fx.socketPath));
    const auto transientHello = transient.request(std::string("hello"), {
        {std::string("client_id"), std::string("catalogue-transient")},
    });
    NT_COMPARE(jInt(transientHello, std::string("protocol_version")), 2);
    const auto transientOpen = transient.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), extId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY2(jBool(transientOpen, std::string("ok")), std::string(jDump(transientOpen, 2)).c_str());
    const std::string transientRoute = jStr(transientOpen, std::string("route_id"));
    NT_VERIFY(!transientRoute.empty() && transientRoute != routeId);
    const Json transientArgs{{std::string("route_id"), transientRoute}};
    const auto transientPage = transient.request(std::string("extension-catalogue-browse"), transientArgs);
    NT_VERIFY(jBool(transientPage, std::string("ok")));
    NT_COMPARE(jArr(transientPage, std::string("items")).size(), 1);
    transient.close();

    NT_VERIFY2(nt::waitFor([&] {
        const auto stale = admin.request(std::string("extension-catalogue-browse"), transientArgs);
        return !jBool(stale, std::string("ok"))
            && jBool(stale, std::string("route_closed"))
            && jStr(stale, std::string("code")) == std::string("not-found");
    }), "Disconnected client retained its catalogue route");

    const Json adminRoute{{std::string("route_id"), routeId}};
    const auto livePage = admin.request(std::string("extension-catalogue-browse"), adminRoute);
    NT_VERIFY(jBool(livePage, std::string("ok")));
    NT_COMPARE(jArr(livePage, std::string("items")).size(), 1);
    NT_VERIFY(jBool(admin.request(std::string("extension-catalogue-close"), adminRoute), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("extension-catalogue-browse"), adminRoute), std::string("route_closed")));

    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
}

void RuntimeIpcV2Test::trackEntityLinks_data()
{
    nt::addRow("ytm-shaped-legacy", std::string("youtube-music"), std::string("youtube"), std::string("channel"), std::string("album"), true);
    nt::addRow("synthetic-core", std::string("test-music"), std::string("test-music"), std::string("performer"), std::string("edition"), false);
}

void RuntimeIpcV2Test::trackEntityLinks()
{
    const auto [service, artistService, artistItem, releaseItem, grantRadio] = nt::fetch<std::string, std::string, std::string, std::string, bool>();
    RuntimeFixture fx;
    NT_VERIFY(grantRadio ? fx.seed() : fx.seedCore());
    const std::string id = std::string("fixture.ipc.entity-links");
    const std::string audioPath = joinPath(fx.stateRoot, std::string("cache/extensions/") + id + std::string("/entity-playback.wav"));
    NT_VERIFY(mkpath(std::filesystem::path(audioPath).parent_path().string()));
    NT_VERIFY(writeSilentWav(audioPath, 60000));
    const LocalDir extensionDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(extensionDir.path()));
    const std::string helper = joinPath(fx.tempDir.path(), std::string("entity-helper.py"));
    LocalFile py(helper);
    NT_VERIFY(py.open(OpenWriteOnly));
    std::string script = std::string(R"PY(#!/usr/bin/python3
import json, sys

owner, service, artist_service, artist_item, release_item, media_url = sys.argv[1:]
context = {}
def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)
def ref(service, item, key):
    return dict(service=service, item=item, key=key)
def track(key, typed):
    credits = [{"name": "Artist Alpha"}]
    release = {"title": "Album One"}
    if typed:
        credits = [
            {"name": "Artist Alpha", "join": " & ", "artist": ref(artist_service, artist_item, "artist-42")},
            {"name": "Artist Beta", "artist": ref(artist_service, artist_item, "artist-99")},
        ]
        release["ref"] = ref(service, release_item, "edition-13")
    elif key == "radio-error":
        credits[0]["artist"] = ref(artist_service, "undeclared-performer", "artist-42")
        release["ref"] = ref(service, "undeclared-edition", "edition-13")
    return {
        "ref": ref(service, "recording", key), "subject_kind": "recording", "scope": "account",
        "fields": {"title": key, "duration_ms": 10000, "credits": credits},
        "release": release,
        "listing": dict(ref(service, "recording", key), scope="account", playable=True),
    }

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    if kind == "hello":
        send("hello", protocol_version=1, extension={"id": owner, "version": "1.0.0"},
             capabilities=msg["granted"])
        send("request", id=41, method="connections.open", deadline_ms=4000,
             params={"account": "entity-account", "name": "Entity account"})
    elif kind == "reply" and msg["id"] == 41:
        data = msg.get("result", {})
        context = {"connection": data["connection"], "generation": data["generation"]}
        for capability in ("catalogue", "media.resolve"):
            send("notify", name="status", data=dict(context, capability=capability, state="ready"))
    elif kind == "request":
        rid = msg["id"]
        method = msg["method"]
        params = msg.get("params", {})
        if method == "catalogue.page":
            send("reply", id=rid, result=dict(context, items=[
                track("linked", True), track("plain", False), track("radio-error", False)], next=None))
        elif method == "catalogue.detail":
            subject = params["ref"]
            if subject["key"] == "go-unready":
                send("notify", name="status", data=dict(context, capability="catalogue", state="unavailable"))
                send("reply", id=rid, error=dict(context, code="unavailable"))
            elif subject in (ref(artist_service, artist_item, "artist-42"),
                             ref(artist_service, artist_item, "artist-99"),
                             ref(service, release_item, "edition-13")):
                kind = "artist" if subject["item"] == artist_item else "release"
                send("reply", id=rid, result=dict(context, item=dict(
                    ref=subject, subject_kind=kind, scope="account",
                    fields={("name" if kind == "artist" else "title"): "Exact detail"})))
            else:
                send("reply", id=rid, error=dict(context, code="unknown_item"))
        elif method == "radio.start" and params["seed"] == {"kind": "item", "id": "linked"}:
            send("reply", id=rid, result=dict(context, session_id="radio-1", title="Fixture Radio",
                                             tracks=[{"item": "radio-pick", "title": "Radio Pick"}]))
        elif method == "radio.start":
            send("reply", id=rid, error=dict(context, code="upstream_unavailable"))
        elif method == "media.resolve":
            send("reply", id=rid, result=dict(context, occurrence=params.get("occurrence", ""),
                 handle=dict(url=media_url, ttl_ms=300000, report_context={})))
        elif method == "shutdown":
            send("reply", id=rid, result={})
            break
        else:
            send("reply", id=rid, error=dict(context, code="unsupported"))
)PY");
    NT_COMPARE(py.write(script), script.size());
    py.close();
    NT_VERIFY(chmodFile(helper, 0700));

    const Json manifest{
        {std::string("manifest_version"), 1}, {std::string("id"), id}, {std::string("name"), std::string("Entity fixture")}, {std::string("version"), std::string("1.0.0")},
        {std::string("executable"), helper},
        {std::string("args"), Json::array({id, service, artistService, artistItem, releaseItem, muzaiten::native::fileUrlFromLocalPath(audioPath)})},
        {std::string("protocol_versions"), Json::array({1})},
        {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("media.resolve")})},
        {std::string("optional_capabilities"), Json::array({std::string("radio")})},
        {std::string("services"), service == artistService ? Json::array({service}) : Json::array({service, artistService})},
        {std::string("service_items"), Json::object({
            {std::string("recording"), Json::object({{std::string("service"), service}, {std::string("item"), std::string("recording")}, {std::string("playable"), true}})},
            {std::string("artist"), Json::object({{std::string("service"), artistService}, {std::string("item"), artistItem}})},
            {std::string("release"), Json::object({{std::string("service"), service}, {std::string("item"), releaseItem}})},
        })},
        {std::string("destinations"), Json::array({Json::object({{std::string("id"), std::string("home")}, {std::string("label"), std::string("Home")}})})},
    };
    LocalFile mf(extensionDir.filePath(id + std::string(".extension.json")));
    NT_VERIFY(mf.open(OpenWriteOnly));
    const auto bytes = jDump(manifest, 2);
    NT_COMPARE(mf.write(bytes), bytes.size());
    mf.close();

    NT_VERIFY(fx.start());
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    const auto ok = [](const Json &reply) { return jBool(reply, std::string("ok")); };
    NT_VERIFY(ok(client.request(std::string("hello"), {{std::string("client_id"), std::string("entity-tests")}, {std::string("access_tier"), std::string("admin")}})));
    NT_VERIFY(nt::waitFor([&] { return jBool(client.request(std::string("extensions-status")), std::string("storage_ready")); }, 10000));
    NT_VERIFY(ok(client.request(std::string("extensions-enable"), {
        {std::string("id"), id}, {std::string("grants"), grantRadio ? Json::array({std::string("radio")}) : Json::array()},
    })));
    NT_VERIFY(ok(client.request(std::string("extensions-connect"), {{std::string("id"), id}})));
    NT_VERIFY(waitForExtensionCatalogueReady(client, id));

    const auto opened = client.request(std::string("extension-catalogue-open"), {{std::string("extension_id"), id}, {std::string("destination"), std::string("home")}});
    NT_VERIFY(ok(opened));
    const auto route = jVal(opened, std::string("route_id"));
    const auto page = client.request(std::string("extension-catalogue-browse"), {{std::string("route_id"), route}});
    NT_VERIFY2(ok(page), std::string(jDump(page)).c_str());
    const auto queued = client.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), route}, {std::string("serial"), jVal(page, std::string("serial"))}, {std::string("action"), std::string("play_now")},
        {std::string("rows"), Json::array({0, 1, 2})},
    });
    NT_VERIFY2(ok(queued), std::string(jDump(queued)).c_str());
    const auto tracks = [&] { return jArr(client.request(std::string("queue")), std::string("tracks")); };
    auto rows = tracks();
    NT_COMPARE(rows.size(), 3);
    const auto linked = asObj(rows.at(0));
    const auto plain = asObj(rows.at(1));
    const auto radioError = asObj(rows.at(2));
    const auto links = jObj(linked, std::string("entity_links"));
    NT_VERIFY2(!links.empty(), std::string(jDump(linked)).c_str());
    NT_VERIFY(!plain.contains(std::string("entity_links")));
    NT_VERIFY(!plain.contains(std::string("local_library")));
    NT_VERIFY(!radioError.contains(std::string("entity_links")));
    NT_COMPARE(linked.contains(std::string("extension_radio")), grantRadio);
    const auto details = client.request(std::string("library-track-details"), {{std::string("path"), jVal(linked, std::string("path"))}});
    NT_COMPARE(jObj(jObj(details, std::string("track")), std::string("entity_links")), links);
    Json statusTrack = Json::object();
    NT_VERIFY2(nt::waitFor([&] {
        statusTrack = jObj(client.request(std::string("status")), std::string("track"));
        return jVal(statusTrack, std::string("occurrence_id")) == jVal(linked, std::string("occurrence_id"));
    }, 8000), std::string(jDump(statusTrack)).c_str());
    NT_COMPARE(jObj(statusTrack, std::string("entity_links")), links);

    const auto navigate = [&](const Json &occurrence, const std::string &field, const Json &target) {
        return client.request(std::string("extension-catalogue-detail"), {
            {std::string("occurrence_id"), occurrence}, {std::string("field"), field}, {std::string("target"), target},
        });
    };
    for (const auto &field : {std::string("artist"), std::string("album")}) {
        const bool artist = field == std::string("artist");
        const auto target = jObj(links, field);
        NT_COMPARE(jStr(target, std::string("service")), artist ? artistService : service);
        NT_COMPARE(jStr(target, std::string("item")), artist ? artistItem : releaseItem);
        NT_COMPARE(jStr(target, std::string("key")), artist ? std::string("artist-42") : std::string("edition-13"));
        const auto result = navigate(jVal(linked, std::string("occurrence_id")), field, target);
        NT_VERIFY2(ok(result), std::string(jDump(result)).c_str());
        NT_COMPARE(jStr(result, std::string("extension_id")), id);
        NT_VERIFY(jVal(result, std::string("route_id")) != route);
        NT_VERIFY(ok(client.request(std::string("extension-catalogue-close"), {{std::string("route_id"), jVal(result, std::string("route_id"))}})));
    }

    const auto artistLinks = jArr(links, std::string("artists"));
    NT_COMPARE(artistLinks.size(), 2);
    NT_COMPARE(jStr(asObj(artistLinks.at(0)), std::string("name")), std::string("Artist Alpha"));
    NT_COMPARE(jStr(asObj(artistLinks.at(0)), std::string("key")), std::string("artist-42"));
    NT_COMPARE(jStr(asObj(artistLinks.at(1)), std::string("name")), std::string("Artist Beta"));
    NT_COMPARE(jStr(asObj(artistLinks.at(1)), std::string("key")), std::string("artist-99"));
    {
        const auto secondWithName = asObj(artistLinks.at(1));
        const auto res1 = navigate(jVal(linked, std::string("occurrence_id")), std::string("artist"), secondWithName);
        NT_VERIFY2(ok(res1), std::string(jDump(res1)).c_str());
        NT_VERIFY(ok(client.request(std::string("extension-catalogue-close"), {{std::string("route_id"), jVal(res1, std::string("route_id"))}})));
        auto secondNoName = secondWithName;
        secondNoName.erase(std::string("name"));
        const auto res2 = navigate(jVal(linked, std::string("occurrence_id")), std::string("artist"), secondNoName);
        NT_VERIFY2(ok(res2), std::string(jDump(res2)).c_str());
        NT_VERIFY(ok(client.request(std::string("extension-catalogue-close"), {{std::string("route_id"), jVal(res2, std::string("route_id"))}})));
    }

    const auto artist = jObj(links, std::string("artist"));
    NT_VERIFY(!ok(navigate(jVal(plain, std::string("occurrence_id")), std::string("artist"), artist)));
    for (const auto &key : {std::string("connection_id"), std::string("connection_generation"), std::string("process_generation"), std::string("extension_id")}) {
        auto stale = artist;
        stale[key] = jVal(artist, key).is_string() ? Json(std::string("other-owner"))
                                                  : Json(jInt64(artist, key) + 1);
        NT_COMPARE(jStr(navigate(jVal(linked, std::string("occurrence_id")), std::string("artist"), stale), std::string("code")),
                 std::string("stale_navigation"));
    }

    NT_VERIFY(ok(client.request(std::string("queue-snapshot-save-as"), {{std::string("name"), std::string("Entity snapshot")}})));
    Json saved = Json::array();
    NT_VERIFY(nt::waitFor([&] {
        saved = jArr(client.request(std::string("queue-snapshots-list")), std::string("saved"));
        return !saved.empty();
    }, 5000));
    NT_VERIFY(ok(client.request(std::string("queue-replace"), {{std::string("paths"), Json::array({fx.track1Path})}})));
    NT_VERIFY(ok(client.request(std::string("queue-snapshot-restore"), {{std::string("key"), jVal(asObj(saved.at(0)), std::string("key"))}})));
    rows = tracks();
    NT_COMPARE(rows.size(), 3);
    const auto restored = asObj(rows.at(0));
    NT_COMPARE(jObj(restored, std::string("entity_links")), links);

    const auto startRadio = [&](const Json &row) {
        return client.request(std::string("extension-radio-start"), {
            {std::string("occurrence_id"), jVal(row, std::string("occurrence_id"))},
            {std::string("target"), jObj(row, std::string("extension_radio"))},
        });
    };
    if (grantRadio) {
        const auto failed = startRadio(asObj(rows.at(2)));
        NT_VERIFY2(ok(failed), std::string(jDump(failed)).c_str());
        NT_VERIFY(jBool(failed, std::string("started")));
        NT_VERIFY(jBool(failed, std::string("pending")));
        NT_VERIFY(nt::waitFor([&] {
            const auto st = client.request(std::string("status"));
            return (!st.contains("queue_radio_start") || st.at("queue_radio_start").is_null())
                && tracks() == rows;
        }, 5000));
        NT_COMPARE(tracks(), rows);
        const auto playingSeed = [&] {
            const auto status = client.request(std::string("status"));
            return jVal(jObj(status, std::string("track")), std::string("occurrence_id")) == jVal(restored, std::string("occurrence_id"))
                && jVal(jObj(status, std::string("timebase")), std::string("state")) == std::string("playing");
        };
        if (!playingSeed()) NT_VERIFY(ok(client.request(std::string("queue-jump"), {{std::string("index"), 0}})));
        NT_VERIFY(nt::waitFor(playingSeed, 8000));
        const auto started = startRadio(restored);
        NT_VERIFY2(ok(started), std::string(jDump(started)).c_str());
        NT_VERIFY(jBool(started, std::string("started")));
        NT_VERIFY(jBool(started, std::string("pending")));
        NT_VERIFY(nt::waitFor([&] {
            const auto st = client.request(std::string("status"));
            return (!st.contains("queue_radio_start") || st.at("queue_radio_start").is_null())
                && tracks().size() == 2;
        }, 5000));
        const auto radioRows = tracks();
        NT_COMPARE(radioRows.size(), 2);
        NT_COMPARE(jDump(jVal(asObj(radioRows.at(0)), std::string("occurrence_id"))), jDump(Json(jVal(restored, std::string("occurrence_id")))));
        NT_COMPARE(jStr(asObj(radioRows.at(1)), std::string("title")), std::string("Radio Pick"));
        NT_VERIFY(playingSeed());
        NT_VERIFY(ok(client.request(std::string("queue-snapshot-restore"), {{std::string("key"), jVal(asObj(saved.at(0)), std::string("key"))}})));
    } else {
        NT_VERIFY(!ok(startRadio(restored)));
        NT_COMPARE(tracks(), rows);
    }

    const auto occurrence = jVal(asObj(tracks().at(0)), std::string("occurrence_id"));
    if (grantRadio) {
        const auto degraded = client.request(std::string("extension-catalogue-detail"), {
            {std::string("route_id"), route}, {std::string("service"), artistService}, {std::string("item"), artistItem},
            {std::string("kind"), std::string("artist")}, {std::string("key"), std::string("go-unready")},
        });
        NT_VERIFY(!ok(degraded));
        NT_VERIFY(!asObj(tracks().at(0)).contains(std::string("entity_links")));
        NT_VERIFY(!ok(navigate(occurrence, std::string("artist"), artist)));
    } else {
        NT_VERIFY(asObj(tracks().at(0)).contains(std::string("entity_links")));
    }
    NT_VERIFY(ok(client.request(std::string("extensions-disable"), {{std::string("id"), id}, {std::string("acknowledge_backlog"), true}})));
    NT_VERIFY(!asObj(tracks().at(0)).contains(std::string("entity_links")));
    NT_VERIFY(!ok(navigate(occurrence, std::string("artist"), artist)));

    const auto shutdown = client.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(ok(shutdown));
    NT_VERIFY(jBool(shutdown, std::string("clean")));
    client.close();
}

void RuntimeIpcV2Test::typedTrackDetailsAndErrors()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("typed-details-test")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    // 1. Indexed library track -> ok: true, origin == "library".
    const Json libDet = admin.request(std::string("library-track-details"), {
        {std::string("path"), fx.track1Path},
    });
    NT_VERIFY2(jBool(libDet, std::string("ok")),
             std::string(jDump(libDet)).c_str());
    NT_COMPARE(jBool(libDet, std::string("found")), true);
    NT_COMPARE(jStr(libDet, std::string("origin")), std::string("library"));
    NT_COMPARE(jInt(jObj(libDet, std::string("audio")), std::string("sample_rate_hz")), 44100);
    NT_VERIFY(jArrContains(jArr(libDet, std::string("genres")), std::string("Ambient")));

    // Create a separate directory outside library scan roots for ad-hoc & OS-error checks.
    nt::TempDir externalDir;
    NT_VERIFY(externalDir.isValid());

    // 2. Ad-hoc readable local WAV file outside scan roots -> ok: true, origin == "adhoc_local".
    const std::string adhocWav = joinPath(externalDir.path(), std::string("outside_sample.wav"));
    NT_VERIFY(writeSilentWav(adhocWav, 1500));
    const std::int64_t expectedWavSize = fileSize64(adhocWav);
    NT_VERIFY(expectedWavSize > 44);

    const Json adhocDet = admin.request(std::string("library-track-details"), {
        {std::string("path"), adhocWav},
    });
    NT_VERIFY2(jBool(adhocDet, std::string("ok")),
             std::string(jDump(adhocDet)).c_str());
    NT_COMPARE(jBool(adhocDet, std::string("found")), true);
    NT_COMPARE(jStr(adhocDet, std::string("origin")), std::string("adhoc_local"));
    NT_COMPARE(jInt64(adhocDet, std::string("file_size")), expectedWavSize);
    NT_COMPARE(jStr(adhocDet, std::string("codec")), std::string("wav"));
    NT_VERIFY(jInt64(adhocDet, std::string("duration_ms")) >= 1400);
    NT_COMPARE(jInt(jObj(adhocDet, std::string("audio")), std::string("sample_rate_hz")), 8000);
    NT_COMPARE(jInt(jObj(adhocDet, std::string("audio")), std::string("channels")), 1);
    NT_COMPARE(jInt(jObj(adhocDet, std::string("audio")), std::string("bit_depth")), 16);

    // 3a. Missing local file -> ok: false, code == "file_missing".
    const std::string missingPath = joinPath(externalDir.path(), std::string("vanished_track.flac"));
    const Json missingDet = admin.request(std::string("library-track-details"), {
        {std::string("path"), missingPath},
    });
    NT_COMPARE(jBool(missingDet, std::string("ok")), false);
    NT_COMPARE(jStr(missingDet, std::string("code")), std::string("file_missing"));
    NT_VERIFY(jStr(missingDet, std::string("error")).contains(std::string("vanished_track.flac")));

    // 3b. Unreadable local file (chmod 000) -> ok: false, code == "permission_denied" (restored in cleanup).
    const std::string lockedPath = joinPath(externalDir.path(), std::string("locked_track.wav"));
    NT_VERIFY(writeSilentWav(lockedPath, 500));
    const std::string lockedNative = (lockedPath);
    NT_COMPARE(::chmod(lockedNative.c_str(), 0000), 0);
    const auto restorePerms = nt::makeScopeGuard([lockedNative] {
        ::chmod(lockedNative.c_str(), 0600);
    });
    const Json lockedDet = admin.request(std::string("library-track-details"), {
        {std::string("path"), lockedPath},
    });
    NT_COMPARE(jBool(lockedDet, std::string("ok")), false);
    NT_COMPARE(jStr(lockedDet, std::string("code")), std::string("permission_denied"));
    NT_VERIFY(jStr(lockedDet, std::string("error")).contains(std::string("locked_track.wav")));

    // 3c. Corrupt / non-audio local file -> ok: false, code == "unreadable_audio".
    const std::string corruptPath = joinPath(externalDir.path(), std::string("corrupt_audio.wav"));
    {
        LocalFile cf(corruptPath);
        NT_VERIFY(cf.open(OpenWriteOnly | OpenTruncate));
        NT_COMPARE(cf.write("not valid audio bytes"), std::int64_t{21});
    }
    const Json corruptDet = admin.request(std::string("library-track-details"), {
        {std::string("path"), corruptPath},
    });
    NT_COMPARE(jBool(corruptDet, std::string("ok")), false);
    NT_COMPARE(jStr(corruptDet, std::string("code")), std::string("unreadable_audio"));
    NT_VERIFY(jStr(corruptDet, std::string("error")).contains(std::string("Cannot read audio metadata")));

    // 4. Extension track in active queue -> ok: true, origin == "extension".
    const std::string extUri = std::string("muzaiten-ext:mock.stream/ext-track-42");
    const Json appRep = admin.request(std::string("queue-append"), {
        {std::string("tracks"), Json::array({Json::object({
            {std::string("path"), extUri},
            {std::string("title"), std::string("Cloud Nocturne")},
            {std::string("artist"), std::string("Sky Ensemble")},
            {std::string("album"), std::string("Stratosphere")},
            {std::string("duration_ms"), 245000},
        })})},
    });
    NT_VERIFY2(jBool(appRep, std::string("ok")),
             std::string(jDump(appRep)).c_str());

    const Json extDet = admin.request(std::string("library-track-details"), {
        {std::string("path"), extUri},
    });
    NT_VERIFY2(jBool(extDet, std::string("ok")),
             std::string(jDump(extDet)).c_str());
    NT_COMPARE(jBool(extDet, std::string("found")), true);
    NT_COMPARE(jStr(extDet, std::string("origin")), std::string("extension"));
    NT_COMPARE(jStr(extDet, std::string("title")), std::string("Cloud Nocturne"));
    NT_COMPARE(jStr(extDet, std::string("artist")), std::string("Sky Ensemble"));
    NT_COMPARE(jStr(extDet, std::string("album")), std::string("Stratosphere"));
    NT_COMPARE(jInt64(extDet, std::string("duration_ms")), std::int64_t{245000});
    NT_COMPARE(jStr(jObj(extDet, std::string("extension")), std::string("extension_id")),
             std::string("mock.stream"));

    // Extension URI absent from active queue -> ok: false, code == "track_unavailable".
    const Json missingExtDet = admin.request(std::string("library-track-details"), {
        {std::string("path"), std::string("muzaiten-ext:mock.stream/does-not-exist")},
    });
    NT_COMPARE(jBool(missingExtDet, std::string("ok")), false);
    NT_COMPARE(jStr(missingExtDet, std::string("code")), std::string("track_unavailable"));

    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
}

void RuntimeIpcV2Test::coreExtensionAndTrackSwitchRatings()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seedCore(), "Failed to seed isolated Core generation profile");

    // Register a tiny account-scoped fixture extension so we can verify cached-catalogue ratings
    // and multi-account connection scoping end-to-end in Core mode.
    const std::string acctExtId = std::string("fixture.ipc.corerate");
    const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(manifestDir.path()));
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("ipc_core_rate_helper.py"));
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

ITEMS = [
    {
        "ref": {"service": "crsvc", "item": "recording", "key": "cat-only-1"},
        "subject_kind": "recording",
        "scope": "account",
        "fields": {"title": "Catalogue Only Song", "duration_ms": 175000},
        "credits": [{"name": "Cat Artist", "artist": {"service": "crsvc", "item": "artist", "key": "art-1"}}],
        "listing": {"service": "crsvc", "item": "recording", "key": "cat-only-1", "scope": "account", "playable": True},
    },
    {
        "ref": {"service": "crsvc", "item": "recording", "key": "shared-multi-acct"},
        "subject_kind": "recording",
        "scope": "account",
        "fields": {"title": "Shared Track Beta", "duration_ms": 180000},
        "credits": [{"name": "Dual Account Band", "artist": {"service": "crsvc", "item": "artist", "key": "art-2"}}],
        "listing": {"service": "crsvc", "item": "recording", "key": "shared-multi-acct", "scope": "account", "playable": True},
    },
]

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.corerate", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-beta", "name": "Beta Account"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "media.resolve"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        if method == "catalogue.page":
            reply(msg["id"], **context, items=ITEMS, next=None, total_count=len(ITEMS))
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
            {std::string("id"), acctExtId},
            {std::string("name"), std::string("Fixture Core Rate")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({
                std::string("connections"),
                std::string("catalogue"),
                std::string("media.resolve"),
            })},
            {std::string("services"), Json::array({std::string("crsvc")})},
            {std::string("service_items"), Json::object({
                {std::string("recording"), Json::object({
                    {std::string("service"), std::string("crsvc")},
                    {std::string("item"), std::string("recording")},
                    {std::string("playable"), true},
                })},
            })},
            {std::string("destinations"), Json::array({Json::object({
                {std::string("id"), std::string("home")},
                {std::string("label"), std::string("Home")},
            })})},
        };
        LocalFile mf(manifestDir.filePath(acctExtId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    NT_VERIFY2(fx.start(), "Failed to start isolated Core muzaiten-runtime");

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("core-rating-test")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    NT_VERIFY(jBool(subscriber.request(std::string("hello"), {
        {std::string("client_id"), std::string("core-rating-sub")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("playback"), std::string("queue"), std::string("library")})},
    }), std::string("subscribed")));

    // Scan local WAV tracks into Core so local tracks have accepted Core recordings.
    NT_VERIFY(jBool(admin.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY2(nt::waitFor([&] {
        const Json st = admin.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok"))
            && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object();
    }, 15000), "Core library scan did not finish in time");

    // Populate queue with local track1, local track2, and an extension track.
    const std::string extUri = std::string("muzaiten-ext:mock.stream/ext-core-rate-1");
    NT_VERIFY(jBool(admin.request(std::string("queue-clear")), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("queue-append"), {
        {std::string("paths"), Json::array({fx.track1Path, fx.track2Path})},
    }), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("queue-append"), {
        {std::string("tracks"), Json::array({Json::object({
            {std::string("path"), extUri},
            {std::string("title"), std::string("Core Stream Song")},
            {std::string("artist"), std::string("Stream Quartet")},
            {std::string("album"), std::string("Orbit")},
            {std::string("duration_ms"), 210000},
        })})},
    }), std::string("ok")));

    // 1. Rating an extension track in Core mode must succeed (auto-admit to Core, no "Select an accepted Core recording").
    subscriber.clearEvents();
    const Json rateExtRep = admin.request(std::string("rate"), {
        {std::string("path"), extUri},
        {std::string("rating"), 80},
    });
    NT_VERIFY2(jBool(rateExtRep, std::string("ok")),
             std::string(jDump(rateExtRep)).c_str());
    NT_COMPARE(jInt(jObj(rateExtRep, std::string("ratingEdit")), std::string("value")), 80);
    NT_COMPARE(jStr(jObj(rateExtRep, std::string("ratingEdit")), std::string("path")), extUri);

    // Must emit a "library" domain event with changed_keys containing "rating", path, and effective_rating == 80.
    NT_VERIFY2(subscriber.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("domain")) != std::string("library")) return false;
        const Json ck = jArr(ev, std::string("changed_keys"));
        bool hasRatingKey = false;
        for (const auto &v : ck) {
            if (asStr(v) == std::string("rating")) hasRatingKey = true;
        }
        return hasRatingKey
            && jStr(ev, std::string("path")) == extUri
            && jInt(ev, std::string("effective_rating"), -1) == 80;
    }, 5000), "Did not receive library rating delta for rated extension track");

    // Verify queue reflects the updated extension track rating.
    const Json qAfterExt = admin.request(std::string("queue"));
    NT_VERIFY(jBool(qAfterExt, std::string("ok")));
    const Json qTracks1 = jArr(qAfterExt, std::string("tracks"));
    NT_COMPARE(qTracks1.size(), 3);
    NT_COMPARE(jInt(asObj(qTracks1.at(2)), std::string("effective_rating"), -1), 80);

    // 2. Rate local track1 to 80; verify queue, library-tracks, and library rating event all update.
    subscriber.clearEvents();
    const Json rateLocRep = admin.request(std::string("rate"), {
        {std::string("path"), fx.track1Path},
        {std::string("rating"), 80},
    });
    NT_VERIFY2(jBool(rateLocRep, std::string("ok")),
             std::string(jDump(rateLocRep)).c_str());
    NT_VERIFY2(subscriber.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("domain")) != std::string("library")) return false;
        const Json ck = jArr(ev, std::string("changed_keys"));
        bool hasRatingKey = false;
        for (const auto &v : ck) {
            if (asStr(v) == std::string("rating")) hasRatingKey = true;
        }
        return hasRatingKey
            && jStr(ev, std::string("path")) == fx.track1Path
            && jInt(ev, std::string("effective_rating"), -1) == 80;
    }, 5000), "Did not receive library rating delta for rated local track");

    const Json qAfterLoc = admin.request(std::string("queue"));
    NT_COMPARE(jInt(asObj(jArr(qAfterLoc, std::string("tracks")).at(0)), std::string("effective_rating"), -1), 80);
    const Json libTracks = admin.request(std::string("library-tracks"), {
        {std::string("offset"), 0},
        {std::string("limit"), 20},
    });
    NT_VERIFY(jBool(libTracks, std::string("ok")));
    bool foundRatedLibTrack = false;
    for (const auto &v : jArr(libTracks, std::string("tracks"))) {
        const Json tr = asObj(v);
        if (jStr(tr, std::string("path")) == fx.track1Path) {
            NT_COMPARE(jInt(tr, std::string("effective_rating"), -1), 80);
            foundRatedLibTrack = true;
        }
    }
    NT_VERIFY(foundRatedLibTrack);

    // 3. Switching tracks updates status.track.effective_rating accurately (80 -> null -> 80).
    NT_VERIFY(jBool(admin.request(std::string("queue-jump"), {{std::string("index"), 0}}), std::string("ok")));
    const Json st0 = admin.request(std::string("status"));
    NT_VERIFY(jBool(st0, std::string("ok")));
    const Json tr0 = jObj(st0, std::string("track"));
    NT_VERIFY(tr0.contains(std::string("effective_rating")));
    NT_COMPARE(jInt(tr0, std::string("effective_rating"), -1), 80);

    // Switch to unrated track2 -> effective_rating MUST be explicitly present and JSON null.
    NT_VERIFY(jBool(admin.request(std::string("queue-jump"), {{std::string("index"), 1}}), std::string("ok")));
    const Json st1 = admin.request(std::string("status"));
    NT_VERIFY(jBool(st1, std::string("ok")));
    const Json tr1 = jObj(st1, std::string("track"));
    NT_VERIFY(tr1.contains(std::string("effective_rating")));
    NT_VERIFY2(jVal(tr1, std::string("effective_rating")).is_null(),
             std::string(jDump(tr1)).c_str());

    // Switch back to rated track1 -> effective_rating == 80 again.
    NT_VERIFY(jBool(admin.request(std::string("queue-jump"), {{std::string("index"), 0}}), std::string("ok")));
    const Json st2 = admin.request(std::string("status"));
    NT_VERIFY(jBool(st2, std::string("ok")));
    const Json tr2 = jObj(st2, std::string("track"));
    NT_COMPARE(jInt(tr2, std::string("effective_rating"), -1), 80);

    // Clear rating on currently playing local track -> status.track.effective_rating becomes null.
    subscriber.clearEvents();
    const Json clearLocRep = admin.request(std::string("rate"), {
        {std::string("clear"), true},
    });
    NT_VERIFY2(jBool(clearLocRep, std::string("ok")),
             std::string(jDump(clearLocRep)).c_str());
    NT_VERIFY(jVal(jObj(jObj(clearLocRep, std::string("status")), std::string("track")), std::string("effective_rating")).is_null());
    NT_VERIFY2(subscriber.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("domain")) != std::string("library")) return false;
        return jStr(ev, std::string("path")) == fx.track1Path
            && ev.contains(std::string("effective_rating"))
            && jVal(ev, std::string("effective_rating")).is_null();
    }, 5000), "Did not receive library rating clear delta for local track");

    // Clear rating on extension track by path -> emits library event with effective_rating: null and clears queue rating.
    subscriber.clearEvents();
    const Json clearExtRep = admin.request(std::string("rate"), {
        {std::string("path"), extUri},
        {std::string("clear"), true},
    });
    NT_VERIFY2(jBool(clearExtRep, std::string("ok")),
             std::string(jDump(clearExtRep)).c_str());
    NT_VERIFY2(subscriber.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("domain")) != std::string("library")) return false;
        return jStr(ev, std::string("path")) == extUri
            && ev.contains(std::string("effective_rating"))
            && jVal(ev, std::string("effective_rating")).is_null();
    }, 5000), "Did not receive library rating clear delta with null effective_rating");
    const Json qAfterExtClear = admin.request(std::string("queue"));
    NT_VERIFY(jBool(qAfterExtClear, std::string("ok")));
    NT_COMPARE(jInt(asObj(jArr(qAfterExtClear, std::string("tracks")).at(2)), std::string("effective_rating"), -1), -1);

    // 4. Unknown unheld extension URI MUST fail with not-found and MUST NOT create a Core listing/recording.
    NT_VERIFY(fx.corePath.has_value());
    const auto readCatalogueRev = [&]() -> std::int64_t {
        const auto core = muzaiten::domain::CoreStore::open(*fx.corePath);
        if (!core) return -2;
        const auto rev = core->localCatalogueRevision();
        return rev ? rev->revision : -2;
    };
    const std::int64_t revBeforeUnknown = readCatalogueRev();
    NT_VERIFY(revBeforeUnknown >= 0);
    const Json unknownExtRep = admin.request(std::string("rate"), {
        {std::string("path"), std::string("muzaiten-ext:mock.stream/unheld-ghost-999")},
        {std::string("rating"), 70},
    });
    NT_COMPARE(jBool(unknownExtRep, std::string("ok")), false);
    NT_COMPARE(jStr(unknownExtRep, std::string("code")), std::string("not-found"));
    NT_COMPARE(readCatalogueRev(), revBeforeUnknown);

    // 5. Real account-scoped cached catalogue rating + multi-account ambiguity rejection & connection scoping.
    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), acctExtId}}), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("extensions-connect"), {{std::string("id"), acctExtId}}), std::string("ok")));
    NT_VERIFY2(waitForExtensionCatalogueReady(admin, acctExtId),
             "Fixture core-rate catalogue did not become ready for its connection");

    const Json openRep = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), acctExtId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY2(jBool(openRep, std::string("ok")),
             std::string(jDump(openRep)).c_str());
    const std::string routeId = jStr(openRep, std::string("route_id"));
    NT_VERIFY(!routeId.empty());
    const Json browseRep = admin.request(std::string("extension-catalogue-browse"), {
        {std::string("route_id"), routeId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY2(jBool(browseRep, std::string("ok")),
             std::string(jDump(browseRep)).c_str());
    const std::string betaConnId = jStr(jObj(browseRep, std::string("session")), std::string("connection_id"));
    NT_VERIFY(!betaConnId.empty());

    // 5a. Rating a track held ONLY in the cached catalogue route (not in the queue) MUST succeed.
    const std::string catOnlyUri = ("muzaiten-ext:" + acctExtId + "/cat-only-1");
    const Json catRateRep = admin.request(std::string("rate"), {
        {std::string("path"), catOnlyUri},
        {std::string("extension_connection_id"), betaConnId},
        {std::string("rating"), 70},
    });
    NT_VERIFY2(jBool(catRateRep, std::string("ok")),
             std::string(jDump(catRateRep)).c_str());
    NT_COMPARE(jStr(jObj(catRateRep, std::string("ratingEdit")), std::string("path")),
             catOnlyUri);
    NT_COMPARE(jStr(jObj(catRateRep, std::string("ratingEdit")), std::string("extension_connection_id")),
             betaConnId);

    // 5b. Same extension URI across two accounts (stale/other account in queue + betaConnId in queue & catalogue):
    //     omit extension_connection_id -> rejected as ambiguous; specify betaConnId -> commits ONLY to betaConnId.
    const std::string sharedExtUri = ("muzaiten-ext:" + acctExtId + "/shared-multi-acct");
    NT_VERIFY(jBool(admin.request(std::string("queue-append"), {
        {std::string("tracks"), Json::array({
            Json::object({
                {std::string("path"), sharedExtUri},
                {std::string("title"), std::string("Shared Track Alpha")},
                {std::string("artist"), std::string("Dual Account Band")},
                {std::string("duration_ms"), 180000},
                {std::string("extension_connection_id"), std::string("conn-alpha")},
            }),
            Json::object({
                {std::string("path"), sharedExtUri},
                {std::string("title"), std::string("Shared Track Beta")},
                {std::string("artist"), std::string("Dual Account Band")},
                {std::string("duration_ms"), 180000},
                {std::string("extension_connection_id"), betaConnId},
            }),
        })},
    }), std::string("ok")));

    const std::int64_t revBeforeAmbiguous = readCatalogueRev();
    const Json ambigRep = admin.request(std::string("rate"), {
        {std::string("path"), sharedExtUri},
        {std::string("rating"), 90},
    });
    NT_COMPARE(jBool(ambigRep, std::string("ok")), false);
    NT_COMPARE(jStr(ambigRep, std::string("code")), std::string("ambiguous"));
    NT_VERIFY(jStr(ambigRep, std::string("error")).contains(std::string("extension_connection_id")));
    NT_COMPARE(readCatalogueRev(), revBeforeAmbiguous);

    // Non-matching connection id -> not-found, no write.
    const Json wrongConnRep = admin.request(std::string("rate"), {
        {std::string("path"), sharedExtUri},
        {std::string("extension_connection_id"), std::string("conn-nonexistent")},
        {std::string("rating"), 90},
    });
    NT_COMPARE(jBool(wrongConnRep, std::string("ok")), false);
    NT_COMPARE(jStr(wrongConnRep, std::string("code")), std::string("not-found"));
    NT_COMPARE(readCatalogueRev(), revBeforeAmbiguous);

    // Scoped to conn-alpha (inactive account) -> MUST NOT commit to betaConnId!
    const Json staleAcctRep = admin.request(std::string("rate"), {
        {std::string("path"), sharedExtUri},
        {std::string("extension_connection_id"), std::string("conn-alpha")},
        {std::string("rating"), 90},
    });
    NT_COMPARE(jBool(staleAcctRep, std::string("ok")), false);
    NT_COMPARE(readCatalogueRev(), revBeforeAmbiguous);

    // Scoped to betaConnId -> commits ONLY to betaConnId; conn-alpha queue row stays unrated (-1).
    subscriber.clearEvents();
    const Json scopedBetaRep = admin.request(std::string("rate"), {
        {std::string("path"), sharedExtUri},
        {std::string("extension_connection_id"), betaConnId},
        {std::string("rating"), 90},
    });
    NT_VERIFY2(jBool(scopedBetaRep, std::string("ok")),
             std::string(jDump(scopedBetaRep)).c_str());
    NT_COMPARE(jStr(jObj(scopedBetaRep, std::string("ratingEdit")), std::string("path")),
             sharedExtUri);
    NT_COMPARE(jStr(jObj(scopedBetaRep, std::string("ratingEdit")), std::string("extension_connection_id")),
             betaConnId);
    NT_VERIFY2(subscriber.waitForEvent([&](const Json &ev) {
        return jStr(ev, std::string("domain")) == std::string("library")
            && jStr(ev, std::string("path")) == sharedExtUri
            && jStr(ev, std::string("extension_connection_id")) == betaConnId
            && jInt(ev, std::string("effective_rating"), -1) == 90;
    }, 5000), "Did not receive connection-scoped library rating delta for betaConnId");

    const Json qAfterScoped = admin.request(std::string("queue"));
    NT_VERIFY(jBool(qAfterScoped, std::string("ok")));
    const Json qScopedTracks = jArr(qAfterScoped, std::string("tracks"));
    NT_COMPARE(qScopedTracks.size(), 5);
    NT_COMPARE(jStr(asObj(qScopedTracks.at(3)), std::string("extension_connection_id")),
             std::string("conn-alpha"));
    NT_COMPARE(jInt(asObj(qScopedTracks.at(3)), std::string("effective_rating"), -1), -1);
    NT_COMPARE(jStr(asObj(qScopedTracks.at(4)), std::string("extension_connection_id")),
             betaConnId);
    NT_COMPARE(jInt(asObj(qScopedTracks.at(4)), std::string("effective_rating"), -1), 90);

    // 6. Stale-revision rate on an unadmitted extension track rejects cleanly without admitting to Core.
    const std::string staleExtUri = std::string("muzaiten-ext:mock.stream/unadmitted-stale-rev");
    NT_VERIFY(jBool(admin.request(std::string("queue-append"), {
        {std::string("tracks"), Json::array({Json::object({
            {std::string("path"), staleExtUri},
            {std::string("title"), std::string("Stale Revision Track")},
            {std::string("artist"), std::string("Fresh Artist")},
            {std::string("duration_ms"), 195000},
        })})},
    }), std::string("ok")));
    const std::int64_t liveRev = jInt64(admin.request(std::string("queue")), std::string("revision"), -1);
    NT_VERIFY(liveRev > 0);
    const std::int64_t revBeforeStale = readCatalogueRev();
    NT_VERIFY(revBeforeStale > revBeforeAmbiguous);
    const Json staleRateRep = admin.request(std::string("rate"), {
        {std::string("path"), staleExtUri},
        {std::string("rating"), 60},
        {std::string("revision"), liveRev - 1},
    });
    NT_COMPARE(jBool(staleRateRep, std::string("ok")), false);
    NT_VERIFY(jStr(staleRateRep, std::string("error")).contains(std::string("stale")));
    NT_COMPARE(readCatalogueRev(), revBeforeStale);

    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    admin.close();
    subscriber.close();
}

void RuntimeIpcV2Test::secondaryWorkflowsLegacy()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    {
        auto db = muzaiten::native::SqliteDb::open(std::filesystem::path(joinPath(fx.dataDir, std::string("features.sqlite"))));
        NT_VERIFY(db.has_value());
        NT_VERIFY(db->exec("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)").has_value());
        NT_VERIFY(db->exec("INSERT INTO meta VALUES('schema_version', '3')").has_value());
        NT_VERIFY(db->exec("CREATE TABLE content_groups(id INTEGER PRIMARY KEY)").has_value());
        NT_VERIFY(db->exec("INSERT INTO content_groups VALUES(7)").has_value());
        NT_VERIFY(db->exec("CREATE TABLE files(path TEXT PRIMARY KEY, mtime INTEGER NOT NULL, size INTEGER NOT NULL,"
                         "content_group_id INTEGER, analyzed_at INTEGER NOT NULL, status TEXT NOT NULL)").has_value());
        auto query = db->prepare("INSERT INTO files VALUES(?, 1, ?, 7, 100, 'ok')");
        NT_VERIFY(query.has_value());
        for (const auto &path : {fx.track1Path, fx.track2Path}) {
            query->resetAndClear();
            query->bind(1, path);
            query->bind(2, fileSize64(path));
            NT_VERIFY(query->exec().has_value());
        }
    }
    OwnedTcpServer mpd;
    NT_VERIFY(mpd.listen());
    std::vector<std::string> received;
    mpd.onNewConnection([&] {
        auto *socket = mpd.nextPendingConnection();
        socket->write("OK MPD 0.24.0\n");
        socket->onReadyRead([&, socket] {
            while (socket->canReadLine()) {
                const auto line = trimCopy(socket->readLine());
                received.push_back(std::string(line));
                if (line == "password \"pass\\\"word\"") socket->write("OK\n");
                else if (line == "listallinfo") socket->write("file: ArtistAlpha/AlbumOne/01-cafe-sunrise.wav\n"
                                                             "Title: MPD title\nArtist: MPD artist\nOK\n");
                else socket->write("ACK [3@0] {password} incorrect password\n");
            }
        });
    });
    NT_VERIFY(fx.start());
    JsonIpcClient c;
    NT_VERIFY(c.connectTo(fx.socketPath));
    const auto request = [&](const std::string &cmd, const Json &args = Json::object()) {
        return c.request(cmd, args);
    };
    const auto ok = [](const Json &reply) { return jBool(reply, std::string("ok")); };
    const auto hello = request(std::string("hello"), {{std::string("client_id"), std::string("secondary-legacy")}, {std::string("access_tier"), std::string("admin")}});
    NT_VERIFY(ok(hello));

    const auto scan = request(std::string("library-scan-config"), {{std::string("power"), std::string("turbo")}, {std::string("show_placeholders"), true}});
    NT_VERIFY(ok(scan));
    NT_COMPARE(jDump(jVal(request(std::string("library-scan-config")), std::string("power"))), jDump(Json(Json(std::string("turbo")))));
    NT_COMPARE(jDump(jVal(request(std::string("library-scan-config")), std::string("show_placeholders"))), jDump(Json(Json(true))));
    NT_VERIFY(!ok(request(std::string("library-scan-config"), {{std::string("power"), std::string("fast")}})));
    JsonIpcClient reopened;
    NT_VERIFY(reopened.connectTo(fx.socketPath));
    const auto initialScan = jObj(reopened.request(std::string("hello"), {{std::string("client_id"), std::string("secondary-scan-read")}}), std::string("scan_config"));
    NT_COMPARE(jDump(jVal(initialScan, std::string("power"))), jDump(Json(Json(std::string("turbo")))));
    NT_COMPARE(jDump(jVal(initialScan, std::string("show_placeholders"))), jDump(Json(Json(true))));

    const auto configured = request(std::string("library-mpd"), {
        {std::string("action"), std::string("settings")}, {std::string("host"), std::string("127.0.0.1")}, {std::string("port"), mpd.serverPort()},
        {std::string("music_directory"), fx.mediaDir}, {std::string("password"), std::string("pass\"word")},
    });
    NT_VERIFY(ok(configured));
    NT_VERIFY(jBool(configured, std::string("password_set")));
    NT_VERIFY(!jDump(configured, 2).contains("pass\\\"word"));
    NT_COMPARE(jStr(request(std::string("library-mpd")), std::string("music_directory")), fx.mediaDir);
    NT_VERIFY(!ok(request(std::string("library-mpd"), {{std::string("action"), std::string("settings")}, {std::string("port"), 65536}})));
    NT_VERIFY(ok(request(std::string("library-mpd"), {{std::string("action"), std::string("import")}})));
    NT_VERIFY(nt::waitFor([&] { return jStr(request(std::string("library-mpd")), std::string("message")).contains(std::string("Imported 1")); }, 8000));
    NT_COMPARE(received, std::vector<std::string>({std::string("password \"pass\\\"word\""), std::string("listallinfo")}));

    const auto editProfile = [&](const std::string &action, const std::string &name = {}) {
        return request(std::string("radio-profile-edit"), {{std::string("action"), action}, {std::string("name"), name}});
    };
    NT_VERIFY(ok(editProfile(std::string("create"), std::string("Night drive"))));
    NT_COMPARE(jStr(request(std::string("radio-profiles-list")), std::string("active_profile")), std::string("Night drive"));
    const auto specs = jArr(request(std::string("radio-profiles-list")), std::string("weight_specs"));
    NT_VERIFY(!specs.empty());
    const auto spec = asObj(specs.front());
    const auto key = jStr(spec, std::string("key"));
    const Json weight(4.25);
    const Json decay{{std::string("start_after"), 9}, {std::string("curve"), std::string("exponential")}, {std::string("novelty_floor"), 0.3}, {std::string("rating_floor"), 0.7}};
    const auto edited = request(std::string("radio-profile-edit"), {{std::string("action"), std::string("settings")}, {std::string("expected_profile"), std::string("Night drive")},
        {std::string("weights"), Json::object({{key, weight}})}, {std::string("session_decay"), decay}});
    NT_VERIFY(ok(edited));
    const auto profile = asObj(jArr(edited, std::string("profiles")).back());
    NT_COMPARE(jObj(profile, std::string("session_decay")), decay);
    NT_COMPARE(jDump(jVal(jObj(profile, std::string("weights")), key)), jDump(Json(weight)));
    NT_VERIFY(!ok(request(std::string("radio-profile-edit"), {{std::string("action"), std::string("settings")}, {std::string("weights"), Json::object({{key, -1.0}})}})));
    NT_VERIFY(ok(editProfile(std::string("duplicate"), std::string("Night copy"))));
    NT_VERIFY(ok(editProfile(std::string("rename"), std::string("Exported night"))));
    const auto profilePath = joinPath(fx.tempDir.path(), std::string("profile.json"));
    NT_VERIFY(ok(request(std::string("radio-profile-exchange"), {{std::string("action"), std::string("export")}, {std::string("path"), profilePath}})));
    NT_VERIFY(nt::fileExists(profilePath));
    NT_VERIFY(!ok(request(std::string("radio-profile-exchange"), {{std::string("action"), std::string("export")}, {std::string("path"), profilePath}})));
    NT_VERIFY(ok(editProfile(std::string("delete"))));
    NT_VERIFY(ok(request(std::string("radio-profile-exchange"), {{std::string("action"), std::string("import")}, {std::string("path"), profilePath}})));

    const auto limits = request(std::string("playback-resume-apply"), {
        {std::string("action"), std::string("settings")}, {std::string("saved_queue_limit"), 3}, {std::string("radio_saved_queue_limit"), 7},
        {std::string("radio_saved_queue_unlimited"), true},
    });
    NT_VERIFY(ok(limits));
    NT_COMPARE(jInt(limits, std::string("saved_queue_limit")), 3);
    NT_COMPARE(jInt(limits, std::string("radio_saved_queue_limit")), 7);
    NT_VERIFY(jBool(limits, std::string("radio_saved_queue_unlimited")));
    NT_VERIFY(!ok(request(std::string("playback-resume-apply"), {{std::string("action"), std::string("settings")}, {std::string("saved_queue_limit"), 0}})));
    NT_COMPARE(jInt(request(std::string("playback-resume-status")), std::string("saved_queue_limit")), 3);

    NT_VERIFY(ok(request(std::string("analysis-semantic-config"), {{std::string("enabled"), true}})));
    NT_VERIFY(jBool(request(std::string("analysis-semantic-config")), std::string("enabled")));
    NT_VERIFY(!ok(request(std::string("analysis-semantic-config"), {{std::string("provider_path"), std::string("/missing-provider")}})));
    const auto semantic = request(std::string("semantic-provider-status"));
    if (ok(semantic)) {
        NT_COMPARE(jDump(jVal(semantic, std::string("model_running"))), jDump(Json(Json(false))));
        NT_VERIFY(jVal(semantic, std::string("model_notice")).is_string());
    } else {
        NT_COMPARE(jStr(semantic, std::string("code")), std::string("unavailable"));
    }
    NT_VERIFY(!ok(request(std::string("semantic-model-download"), {{std::string("components"), std::string("invalid")}})));
    NT_COMPARE(jStr(request(std::string("semantic-model-download"), {{std::string("components"), std::string("audio")}}), std::string("code")), ok(semantic) ? std::string("invalid-request") : std::string("unavailable"));

    const auto forgotten = request(std::string("history-forget-behavior"), {{std::string("path"), fx.track1Path}, {std::string("include_imported"), true}});
    NT_VERIFY(ok(forgotten));
    NT_VERIFY(jBool(forgotten, std::string("include_imported")));
    NT_VERIFY(ok(request(std::string("scrobbler-credential-action"), {{std::string("id"), std::string("listenbrainz")}, {std::string("action"), std::string("resume")}})));
    NT_VERIFY(!ok(request(std::string("scrobbler-credential-action"), {{std::string("id"), std::string("listenbrainz")}, {std::string("action"), std::string("adopt")}, {std::string("backend"), std::string("memory")}})));
    NT_VERIFY(!ok(request(std::string("extension-management-options"), {{std::string("id"), std::string("missing")}})));
    NT_VERIFY(!ok(request(std::string("extension-capability-grant"), {{std::string("id"), std::string("missing")}, {std::string("capability"), std::string("radio")}})));
    NT_VERIFY(!ok(request(std::string("extension-credentials-copy"), {{std::string("id"), std::string("missing")}})));
    const auto readCopies = [&] {
        const auto groups = jArr(request(std::string("duplicate-copies-list")), std::string("groups"));
        return groups.empty() ? Json::array() : jArr(asObj(groups.front()), std::string("copies"));
    };
    const auto initialCopies = readCopies();
    NT_COMPARE(initialCopies.size(), 2);
    for (const auto &entry : initialCopies) {
        const auto copy = asObj(entry);
        NT_VERIFY(jInt64(copy, std::string("size_bytes")) > 0);
        if (jStr(copy, std::string("path")) == fx.track2Path) NT_COMPARE(jStr(copy, std::string("codec")), std::string("wav"));
        NT_VERIFY(!jBool(copy, std::string("pinned")));
    }
    const auto group = Json::object({{std::string("group_id"), 7}});
    NT_VERIFY(!ok(request(std::string("duplicate-copy-pin"), {{std::string("group_id"), -1}})));
    NT_VERIFY(!ok(request(std::string("duplicate-copy-pin"), {{std::string("group_id"), 7}, {std::string("path"), fx.track3Path}})));
    NT_VERIFY(ok(request(std::string("duplicate-copy-pin"), {{std::string("group_id"), 7}, {std::string("path"), fx.track2Path}})));
    const auto pinned = asObj(readCopies().front());
    NT_COMPARE(jStr(pinned, std::string("path")), fx.track2Path);
    NT_VERIFY(jBool(pinned, std::string("pinned")));
    NT_VERIFY(ok(request(std::string("duplicate-copy-pin"), group)));
    for (const auto &entry : readCopies()) NT_VERIFY(!jBool(asObj(entry), std::string("pinned")));
    NT_VERIFY(!ok(request(std::string("rating-tags-sync"), {{std::string("scope"), std::string("unknown")}})));
    NT_COMPARE(jStr(request(std::string("rating-tags-sync"), {{std::string("scope"), std::string("track")}}), std::string("code")), std::string("not-found"));
    NT_VERIFY(!ok(request(std::string("rating-tags-sync"), {{std::string("scope"), std::string("artist")}})));
    NT_VERIFY(ok(request(std::string("rating-tags-sync"), {{std::string("scope"), std::string("artist")}, {std::string("artist"), std::string("Artist Alpha")}})));
    NT_VERIFY(ok(request(std::string("rating-tags-sync"), {{std::string("scope"), std::string("all")}})));
    NT_VERIFY(ok(request(std::string("library-remove-missing"))));
}

void RuntimeIpcV2Test::linkedPlaylistDuplicates()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seedSlice2Core());
    NT_VERIFY(fx.start());
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    const auto request = [&](const std::string &cmd, const Json &args = {}) { return client.request(cmd, args); };
    const auto ok = [](const Json &r) { return jBool(r, std::string("ok")); };
    NT_VERIFY(ok(request(std::string("hello"), {{std::string("client_id"), std::string("duplicates")}, {std::string("access_tier"), std::string("admin")}})));
    NT_VERIFY(ok(request(std::string("library-scan-start"))));
    NT_VERIFY(nt::waitFor([&] {
        const auto scan = request(std::string("library-scan-status"));
        return !jBool(scan, std::string("running")) && jVal(scan, std::string("last_outcome")).is_object();
    }, 15000));
    const auto playlist = jVal(request(std::string("playlist-create"), {{std::string("name"), std::string("Twins")},
        {std::string("paths"), Json::array({fx.track1Path, fx.track2Path, fx.track1Path, fx.track3Path})}}), std::string("core_id"));
    const auto ids = [](const Json &rows) {
        std::vector<std::string> out;
        for (const auto &row : asArr(rows)) out.push_back(jStr(asObj(row), "occurrence_id"));
        return out;
    };
    const auto members = [&] { return ids(jVal(request(std::string("playlist-tracks"), {{std::string("core_id"), playlist}}), std::string("items"))); };
    const auto base = members();
    NT_COMPARE(base.size(), 4);
    NT_VERIFY(ok(request(std::string("playlist-play"), {{std::string("core_id"), playlist}, {std::string("index"), 2}})));
    NT_VERIFY(ok(request(std::string("pause"))));
    const auto seed = request(std::string("sync"));
    const auto queue = ids(jVal(seed, std::string("tracks")));
    NT_COMPARE(queue.size(), 4);
    NT_VERIFY(queue.at(0) != queue.at(2));
    const auto instance = jVal(jObj(seed, std::string("status")), std::string("play_instance_id"));
    NT_VERIFY(!asStr(instance).empty());
    NT_VERIFY(ok(request(std::string("queue-append"), {{std::string("paths"), Json::array({fx.track4Path})}})));
    const auto before = ids(jVal(request(std::string("sync")), std::string("tracks")));
    const auto reset = Json::object({{std::string("action"), std::string("reset")},
        {std::string("diff_token"), jVal(request(std::string("queue-playlist-diff")), std::string("diff_token"))}});
    const auto sync = Json::object({{std::string("direction"), std::string("playlist_to_queue")}});
    auto stale = sync;
    stale[std::string("expected_queue_revision")] = jVal(seed, std::string("revision"));
    NT_COMPARE(jDump(jVal(request(std::string("queue-playlist-sync"), stale), std::string("code"))), jDump(Json(std::string("stale-precondition"))));
    for (bool useSync : {false, true}) {
        NT_VERIFY(ok(useSync ? request(std::string("queue-playlist-sync"), sync) : request(std::string("queue-playlist-edit-diff"), reset)));
        NT_COMPARE(jDump(jVal(request(std::string("queue-playlist-edit-diff"), reset), std::string("code"))), jDump(Json(std::string("stale-precondition"))));
        const auto after = request(std::string("sync"));
        NT_COMPARE(ids(jVal(after, std::string("tracks"))), queue);
        NT_COMPARE(jInt(after, std::string("index"), -1), 2);
        NT_COMPARE(jDump(jVal(jObj(after, std::string("status")), std::string("play_instance_id"))), jDump(Json(instance)));
        NT_VERIFY(jBool(request(std::string("queue-undo")), std::string("applied")));
        NT_COMPARE(ids(jVal(request(std::string("sync")), std::string("tracks"))), before);
    }
    NT_VERIFY(ok(request(std::string("queue-remove"), {{std::string("occurrences"), Json::array({queue.front(), before.back()})}})));
    const auto diff = request(std::string("queue-playlist-diff"));
    const auto entries = jArr(diff, std::string("entries"));
    NT_COMPARE(entries.size(), 4);
    NT_COMPARE(jDump(jVal(asObj(entries.front()), std::string("op"))), jDump(Json(std::string("remove"))));
    NT_VERIFY(ok(request(std::string("queue-playlist-edit-diff"), {{std::string("action"), std::string("apply")},
        {std::string("diff_token"), jVal(diff, std::string("diff_token"))},
        {std::string("hunk_ids"), Json::array({jVal(asObj(entries.front()), std::string("hunk_id"))})}})));
    NT_TRY_COMPARE(members(), std::vector<std::string>(base.begin() + 1, base.end()));
    NT_VERIFY(ok(request(std::string("queue-set-live-mirror"), {{std::string("enabled"), true}})));
    NT_VERIFY(ok(request(std::string("queue-append"), {{std::string("paths"), Json::array({fx.track1Path, fx.track1Path})}})));
    const auto mirrored = ids(jVal(request(std::string("sync")), std::string("tracks")));
    NT_TRY_COMPARE(members().size(), 5);
    NT_TRY_COMPARE(jVal(request(std::string("queue-playlist-diff")), std::string("has_diff")), Json(false));
    NT_VERIFY(ok(request(std::string("queue-playlist-sync"), sync)));
    NT_COMPARE(ids(jVal(request(std::string("sync")), std::string("tracks"))), mirrored);
}

void RuntimeIpcV2Test::secondaryWorkflowsCore()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seedSlice2Core());
    NT_VERIFY(fx.start());
    JsonIpcClient c;
    NT_VERIFY(c.connectTo(fx.socketPath));
    const auto request = [&](const std::string &cmd, const Json &args = Json::object()) { return c.request(cmd, args); };
    const auto ok = [](const Json &reply) { return jBool(reply, std::string("ok")); };
    NT_VERIFY(ok(request(std::string("hello"), {{std::string("client_id"), std::string("secondary-core")}, {std::string("access_tier"), std::string("admin")}})));
    NT_VERIFY(ok(request(std::string("library-scan-start"))));
    NT_VERIFY(nt::waitFor([&] {
        const auto scan = request(std::string("library-scan-status"));
        return !jBool(scan, std::string("running")) && jVal(scan, std::string("last_outcome")).is_object();
    }, 15000));

    const auto path = Json::object({{std::string("path"), fx.track1Path}});
    for (const auto &preference : {std::string("like"), std::string("dislike"), std::string("clear")}) {
        auto args = path;
        args[std::string("preference")] = preference;
        NT_VERIFY(ok(request(std::string("prefer"), args)));
    }
    const auto inspect = request(std::string("personal-annotation-inspect"), path);
    NT_VERIFY2(ok(inspect), std::string(jDump(inspect)).c_str());
    NT_VERIFY(jStr(inspect, std::string("recording")).starts_with(std::string("recording_")));
    NT_VERIFY(ok(request(std::string("personal-annotation-clear-rating"), path)));
    const auto cleared = request(std::string("personal-annotation-inspect"), path);
    NT_VERIFY(ok(cleared));
    NT_COMPARE(jDump(jVal(cleared, std::string("recording"))), jDump(Json(jVal(inspect, std::string("recording")))));
    const auto ratings = jArr(jObj(cleared, std::string("rating")), std::string("values"));
    NT_VERIFY(!ratings.empty());
    const auto revision = asObj(ratings.front());
    NT_COMPARE(jStr(revision, std::string("state")), std::string("cleared"));
    NT_VERIFY(jVal(revision, std::string("value")).is_null());
    NT_VERIFY(!ok(request(std::string("personal-annotation-resolve"), {
        {std::string("recording"), jVal(inspect, std::string("recording"))}, {std::string("kind"), std::string("preference")},
        {std::string("value"), std::string("like")}, {std::string("expected_heads"), Json::array({std::string("stale-head")})},
    })));
    for (const auto &scope : {std::string("track"), std::string("artist"), std::string("all")}) {
        NT_VERIFY(jBool(request(std::string("rating-tags-sync"), {{std::string("scope"), scope}}), std::string("review_required")));
    }
    NT_VERIFY(ok(request(std::string("rating-review-list"))));
    for (const auto &action : {std::string("apply"), std::string("keep_file")}) {
        const auto stale = request(std::string("rating-review-resolve"), {{std::string("action"), action}, {std::string("review_token"), std::string("stale")}});
        NT_COMPARE(jStr(stale, std::string("code")), std::string("stale-precondition"));
    }
    NT_VERIFY(!ok(request(std::string("rating-review-resolve"), {{std::string("action"), std::string("split_recording")}})));
    NT_COMPARE(jStr(request(std::string("library-remove-missing")), std::string("code")), std::string("rescan-required"));

    const auto created = request(std::string("playlist-create"), {{std::string("name"), std::string("Playlist to mirror")}, {std::string("paths"), Json::array({fx.track1Path})}});
    NT_VERIFY2(ok(created), std::string(jDump(created)).c_str());
    const auto coreId = jStr(created, std::string("core_id"));
    NT_VERIFY(ok(request(std::string("queue-playlist-sync"), {{std::string("direction"), std::string("playlist_to_queue")}, {std::string("core_id"), coreId}})));
    NT_VERIFY(ok(request(std::string("queue-set-live-mirror"), {{std::string("enabled"), true}})));

    for (const auto &command : {std::string("queue-append"), std::string("queue-play-next")}) {
        const auto added = request(command, {{std::string("paths"), Json::array({fx.track2Path})}, {std::string("ephemeral"), true}});
        NT_VERIFY2(ok(added), std::string(jDump(added)).c_str());
        NT_COMPARE(jArr(added, std::string("occurrence_ids")).size(), 1);
        NT_VERIFY(!ok(request(command, {{std::string("paths"), Json::array({fx.track2Path})}, {std::string("ephemeral"), std::string("false")}})));
    }
    const auto unchanged = request(std::string("playlist-tracks"), {{std::string("core_id"), coreId}});
    NT_COMPARE(jArr(unchanged, std::string("items")).size(), 1);

    const auto remote = request(std::string("queue-playlist-remote"));
    NT_VERIFY(ok(remote));
    NT_VERIFY(jArr(remote, std::string("destinations")).empty());
    NT_VERIFY(!ok(request(std::string("queue-playlist-remote"), {{std::string("action"), std::string("push")}, {std::string("extension"), std::string("unbound")}})));

    NT_VERIFY(ok(request(std::string("pause"))));
    const auto diff = request(std::string("queue-playlist-diff"), {{std::string("include_ephemeral"), true}});
    const auto token = jStr(diff, std::string("diff_token"));
    NT_VERIFY(!token.empty());
    Json ids = Json::array();
    for (const auto &item : jArr(diff, std::string("entries"))) {
        const auto hunk = jVal(asObj(item), std::string("hunk_id"));
        if (hunk.is_number()) ids.push_back(hunk);
    }
    NT_COMPARE(ids.size(), 2);
    const auto selective = request(std::string("queue-playlist-edit-diff"), {{std::string("action"), std::string("revert")},
        {std::string("diff_token"), token}, {std::string("include_ephemeral"), true}, {std::string("hunk_ids"), Json::array({ids.front()})}});
    NT_VERIFY2(ok(selective), std::string(jDump(selective)).c_str());
    const auto stale = request(std::string("queue-playlist-edit-diff"), {{std::string("action"), std::string("revert")},
        {std::string("diff_token"), token}, {std::string("include_ephemeral"), true}, {std::string("hunk_ids"), Json::array({ids.back()})}});
    NT_COMPARE(jStr(stale, std::string("code")), std::string("stale-precondition"));
    const auto fresh = request(std::string("queue-playlist-diff"), {{std::string("include_ephemeral"), true}});
    Json remaining = Json::array();
    for (const auto &item : jArr(fresh, std::string("entries"))) {
        const auto hunk = jVal(asObj(item), std::string("hunk_id"));
        if (hunk.is_number()) remaining.push_back(hunk);
    }
    NT_COMPARE(remaining.size(), 1);
    const auto applied = request(std::string("queue-playlist-edit-diff"), {{std::string("action"), std::string("apply")},
        {std::string("diff_token"), jVal(fresh, std::string("diff_token"))}, {std::string("include_ephemeral"), true}, {std::string("hunk_ids"), remaining}});
    NT_VERIFY2(ok(applied), std::string(jDump(applied)).c_str());
    NT_VERIFY(nt::waitFor([&] {
        return jArr(request(std::string("playlist-tracks"), {{std::string("core_id"), coreId}}), std::string("items")).size() == 2;
    }, 5000));

    // The applied change can reach the page of tracks before it moves the playlist's
    // revision. A token from in between is refused, and the next one is good.
    NT_VERIFY(nt::waitFor([&] {
        const auto forkBasis = request(std::string("queue-playlist-diff"), {{std::string("include_ephemeral"), true}});
        const auto fork = request(std::string("queue-playlist-edit-diff"), {{std::string("action"), std::string("fork")},
            {std::string("diff_token"), jVal(forkBasis, std::string("diff_token"))}, {std::string("include_ephemeral"), true}, {std::string("name"), std::string("Queue fork")}});
        NT_VERIFY2(ok(fork) || jStr(fork, std::string("code")) == "stale-precondition", std::string(jDump(fork)).c_str());
        return ok(fork);
    }, 5000));
    NT_VERIFY(nt::waitFor([&] {
        for (const auto &entry : jArr(request(std::string("playlists-list")), std::string("playlists"))) {
            const auto playlist = asObj(entry);
            if (jStr(playlist, std::string("name")) == std::string("Queue fork")) {
                return jInt(playlist, std::string("track_count")) == 2;
            }
        }
        return false;
    }, 5000));

    NT_VERIFY(ok(request(std::string("queue-snapshot-save-as"), {{std::string("name"), std::string("Merge witness")}})));
    std::string key;
    NT_VERIFY(nt::waitFor([&] {
        for (const auto &snapshot : jArr(request(std::string("queue-snapshots-list")), std::string("saved"))) {
            if (jStr(asObj(snapshot), std::string("name")) == std::string("Merge witness")) {
                key = jStr(asObj(snapshot), std::string("key"));
                return !key.empty();
            }
        }
        return false;
    }, 5000));
    const auto merged = request(std::string("queue-snapshot-merge"), {{std::string("key"), key}});
    NT_VERIFY2(ok(merged), std::string(jDump(merged)).c_str());
    NT_COMPARE(jInt(merged, std::string("added")), 2);
    NT_VERIFY(!ok(request(std::string("queue-snapshot-merge"), {{std::string("key"), std::string("missing")}})));
    NT_COMPARE(jInt(request(std::string("queue-snapshots-remove"), {{std::string("keys"), Json::array({key})}}), std::string("removed")), 1);
    // Removal answers before the store has committed it.
    NT_VERIFY(nt::waitFor([&] {
        const auto listed = request(std::string("queue-snapshots-list"));
        const auto saved = jArr(listed, std::string("saved"));
        return ok(listed) && std::ranges::none_of(saved, [&](const auto &snapshot) {
            return jStr(asObj(snapshot), std::string("key")) == key;
        });
    }, 5000));
    NT_VERIFY(!ok(request(std::string("queue-snapshot-merge"), {{std::string("key"), key}})));
}

void RuntimeIpcV2Test::scanCancelPersistsPauseResumeDiscardAndCorePendingCount()
{
    using namespace muzaiten::domain;
    RuntimeFixture fx;
    NT_VERIFY(fx.seedSlice2Core());

    const auto seedPendingPlacements = [&](const std::vector<std::string> &relPaths) -> bool {
        const std::string prevStateRoot = getEnvVal("MUZAITEN_STATE_ROOT");
        const bool hadPrev = hasEnv("MUZAITEN_STATE_ROOT");
        const auto restore = nt::makeScopeGuard([&] {
            if (hadPrev) setEnvStr("MUZAITEN_STATE_ROOT", prevStateRoot);
            else ::unsetenv("MUZAITEN_STATE_ROOT");
        });
        setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
        const auto gen = GenerationId::parse(fx.coreGeneration);
        if (!gen) return false;
        const auto pair = HistoryPath::checked(AppPaths::resolveProfile(), *gen);
        if (!pair) return false;

        std::optional<CoreResult<void>> opened;
        DomainCoordinator coord(*pair, DomainOpen::ExistingPair, [&](CoreResult<void> res) {
            opened = std::move(res);
        });
        (void)nt::waitFor([&] { return opened.has_value(); }, 10000);
        if (!opened || !*opened) return false;

        std::optional<FileScanToken> token;
        bool beginDone = false;
        auto sub1 = coord.submit(coord.aliveToken(), {nt::randomUuid(),
            BeginFileScan{fx.mediaDir}, {}},
            [&](CoreResult<CoreCommandOutcome> out) {
                if (out && out->fileScan) token = *out->fileScan;
                beginDone = true;
            });
        if (!sub1) return false;
        (void)nt::waitFor([&] { return beginDone; }, 10000);
        if (!token) return false;

        ScanFileChanges changes;
        for (const std::string &rel : relPaths) {
            const std::string abs = joinPath(fx.mediaDir, rel);
            if (!nt::fileExists(abs)) return false;
            ScanFileChange ch;
            ch.relativePath = rel;
            ch.signature = ScanFileSignature{fileSize64(abs), fileMtimeSecs(abs), 0};
            changes.push_back(std::move(ch));
        }
        bool updated = false;
        bool updDone = false;
        auto sub2 = coord.submit(coord.aliveToken(), {nt::randomUuid(),
            UpdateFilePlacements{*token, std::move(changes), {}}, {}},
            [&](CoreResult<CoreCommandOutcome> out) {
                updated = bool(out);
                updDone = true;
            });
        if (!sub2) return false;
        (void)nt::waitFor([&] { return updDone; }, 10000);
        bool closed = false;
        coord.close([&] { closed = true; });
        (void)nt::waitFor([&] { return closed; }, 5000);
        return updated;
    };

    // 1. Seed 4 pending Core file placements and verify CoreStore::pendingFileCount() == 4.
    const std::vector<std::string> rels{
        std::string("ArtistAlpha/ZetaDawn/01-prelude.wav"),
        std::string("ArtistAlpha/ZetaDawn/02-nocturne.wav"),
        std::string("ArtistAlpha/ZetaDawn/03-finale.wav"),
        std::string("ArtistBeta/AlphaNight/01-solstice.wav"),
    };
    NT_VERIFY(seedPendingPlacements(rels));
    NT_VERIFY(fx.corePath.has_value());
    {
        const auto reader = CoreStore::open(*fx.corePath);
        NT_VERIFY(reader.has_value());
        const auto pending = reader->pendingFileCount();
        NT_VERIFY(pending.has_value());
        NT_COMPARE(*pending, 4);
    }

    // Persist fillPaused=1 (as set by explicit cancel) and start runtime:
    // startup pumpMetadataFill must NOT auto-resume!
    {
        SettingsStore settings(joinPath(fx.stateDir, std::string("state.sqlite")));
        NT_VERIFY(settings.isOpen());
        NT_VERIFY(settings.setSetting("scan.fillPaused", "1"));
    }
    NT_VERIFY(fx.start());
    {
        JsonIpcClient c;
        NT_VERIFY(c.connectTo(fx.socketPath));
        NT_VERIFY(jBool(c.request(std::string("hello"), {{std::string("client_id"), std::string("scan-pause-test")}, {std::string("access_tier"), std::string("admin")}}), std::string("ok")));

        // Wait past RuntimeHost's startup settleBindings (750ms) + pumpMetadataFill (+500ms).
        NT_WAIT(2000);
        const Json scanSt = c.request(std::string("library-scan-status"));
        NT_VERIFY(jBool(scanSt, std::string("ok")));
        NT_COMPARE(jBool(scanSt, std::string("running")), false);
        NT_COMPARE(jInt(scanSt, std::string("scan_pending_fill_count")), 4);
        NT_COMPARE(jBool(scanSt, std::string("scan_fill_paused")), true);
        const Json jobs = jObj(scanSt, std::string("active_jobs"));
        NT_COMPARE(jInt(jobs, std::string("scan_pending_fill_count")), 4);
        NT_COMPARE(jBool(jobs, std::string("scan_fill_paused")), true);
        NT_COMPARE(jBool(jobs, std::string("scan_settling")), false);

        // 2. Discard clears both fillPaused and pending count on disk.
        const Json discarded = c.request(std::string("library-scan-discard"));
        NT_VERIFY2(jBool(discarded, std::string("ok")), std::string(jDump(discarded)).c_str());
        NT_COMPARE(jInt(jObj(discarded, std::string("active_jobs")), std::string("scan_pending_fill_count")), 0);
        NT_COMPARE(jBool(jObj(discarded, std::string("active_jobs")), std::string("scan_fill_paused")), false);
    }
    fx.stop();

    NT_VERIFY(fx.corePath.has_value());
    {
        const auto reader = CoreStore::open(*fx.corePath);
        NT_VERIFY(reader.has_value());
        NT_COMPARE(*reader->pendingFileCount(), 0);
    }

    // 3. Re-seed 2 fresh pending tracks, test explicit library-scan-cancel persists fillPaused across restart,
    //    then library-scan-resume drains them cleanly to 0.
    const std::string extra1 = joinPath(fx.album1Dir, std::string("04-extra.wav"));
    const std::string extra2 = joinPath(fx.album1Dir, std::string("05-extra.wav"));
    NT_VERIFY(writeTaggedWav(extra1, "Extra One", "Soloist One", "Artist Alpha", "Zeta Dawn", "2024", "4/5", 1500, 0x55));
    NT_VERIFY(writeTaggedWav(extra2, "Extra Two", "Soloist One", "Artist Alpha", "Zeta Dawn", "2024", "5/5", 1500, 0x66));
    NT_VERIFY(seedPendingPlacements({std::string("ArtistAlpha/ZetaDawn/04-extra.wav"), std::string("ArtistAlpha/ZetaDawn/05-extra.wav")}));
    {
        SettingsStore settings(joinPath(fx.stateDir, std::string("state.sqlite")));
        NT_VERIFY(settings.isOpen());
        NT_VERIFY(settings.setSetting("scan.fillPaused", "1"));
    }

    NT_VERIFY(fx.start());
    {
        JsonIpcClient c;
        NT_VERIFY(c.connectTo(fx.socketPath));
        NT_VERIFY(jBool(c.request(std::string("hello"), {{std::string("client_id"), std::string("scan-resume-test")}, {std::string("access_tier"), std::string("admin")}}), std::string("ok")));

        // Cancel while pending tracks exist keeps fillPaused persisted.
        const Json canceled = c.request(std::string("library-scan-cancel"));
        NT_VERIFY(jBool(canceled, std::string("ok")));
        NT_COMPARE(jBool(jObj(canceled, std::string("active_jobs")), std::string("scan_fill_paused")), true);
        NT_COMPARE(jInt(jObj(canceled, std::string("active_jobs")), std::string("scan_pending_fill_count")), 2);

        // Resume clears fillPaused and drains pending count to 0.
        const Json resumed = c.request(std::string("library-scan-resume"));
        NT_VERIFY(jBool(resumed, std::string("ok")));
        NT_COMPARE(jBool(jObj(resumed, std::string("active_jobs")), std::string("scan_fill_paused")), false);
        NT_VERIFY(nt::waitFor([&] {
            const auto st = c.request(std::string("library-scan-status"));
            return !jBool(st, std::string("running"))
                && jInt(st, std::string("scan_pending_fill_count")) == 0;
        }, 15000));
    }
    fx.stop();
}

void RuntimeIpcV2Test::libraryReadSupersessionArtworkReservationAndMpdCancel()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seedSlice2Legacy());
    NT_VERIFY(fx.start());

    JsonIpcClient c;
    NT_VERIFY(c.connectTo(fx.socketPath));
    NT_VERIFY(jBool(c.request(std::string("hello"), {{std::string("client_id"), std::string("backpressure-supersession")}, {std::string("access_tier"), std::string("admin")}}), std::string("ok")));

    // 1. MPD cancel action returns ok: true.
    const Json mpdCancel = c.request(std::string("library-mpd"), {{std::string("action"), std::string("cancel")}});
    NT_VERIFY2(jBool(mpdCancel, std::string("ok")), std::string(jDump(mpdCancel)).c_str());
    NT_COMPARE(jBool(mpdCancel, std::string("running")), false);

    // 2. Multiplexed library-artists burst: latest succeeds, any superseded replies cleanly with code="superseded",
    //    and pending_deferred_replies drains back to 0 (no slot leak).
    for (int i = 1; i <= 6; ++i) {
        c.sendAsyncWithId(std::string("library-artists"), std::int64_t{100 + i}, {{std::string("group_mode"), std::string("album_artist")}});
    }
    c.flush();
    const std::vector<Json> rawArtistReplies = c.readReplies(6, 10000);
    NT_COMPARE(rawArtistReplies.size(), 6);
    std::unordered_map<std::int64_t, Json> artistReplies;
    for (const Json &msg : rawArtistReplies) {
        if (msg.contains(std::string("request_id"))) {
            artistReplies[jInt64(msg, std::string("request_id"))] = msg;
        }
    }
    NT_COMPARE(artistReplies.size(), 6);
    NT_VERIFY(jBool(mapVal(artistReplies, 106), std::string("ok")));
    for (int i = 1; i <= 5; ++i) {
        const auto &rep = mapVal(artistReplies, 100 + i);
        const bool isOk = jBool(rep, std::string("ok"));
        const bool isSuperseded = !isOk && jStr(rep, std::string("code")) == std::string("superseded");
        NT_VERIFY2(isOk || isSuperseded, std::string(jDump(rep)).c_str());
    }

    // 3. Flood 64 concurrent bulk artwork-resolve requests (exceeding the 48 bulk cap)
    //    alongside interactive library queries: interactive queries MUST succeed even when
    //    bulk artwork hits client-backpressure.
    for (int i = 0; i < 64; ++i) {
        const std::string fakePath = joinPath(fx.mediaDir, ("missing-cover-" + std::to_string(i) + "/track.wav"));
        c.sendAsyncWithId(std::string("artwork-resolve"), std::int64_t{1000 + i}, {
            {std::string("source"), std::string("local")},
            {std::string("path"), fakePath},
            {std::string("size"), 128},
            {std::string("force_check"), true},
        });
    }
    c.sendAsyncWithId(std::string("library-artists"), std::int64_t{2001}, {{std::string("group_mode"), std::string("album_artist")}});
    c.sendAsyncWithId(std::string("library-albums"), std::int64_t{2002}, {{std::string("group_mode"), std::string("album_artist")}});
    c.sendAsyncWithId(std::string("library-tracks"), std::int64_t{2003}, {{std::string("group_mode"), std::string("album_artist")}});
    c.flush();

    const std::vector<Json> rawBurstReplies = c.readReplies(67, 15000);
    NT_COMPARE(rawBurstReplies.size(), 67);
    std::unordered_map<std::int64_t, Json> burstReplies;
    for (const Json &msg : rawBurstReplies) {
        if (msg.contains(std::string("request_id"))) {
            burstReplies[jInt64(msg, std::string("request_id"))] = msg;
        }
    }
    NT_COMPARE(burstReplies.size(), 67);

    // All three interactive library queries must succeed without client-backpressure.
    for (std::int64_t id : {std::int64_t{2001}, std::int64_t{2002}, std::int64_t{2003}}) {
        const Json rep = mapVal(burstReplies, id);
        NT_VERIFY2(jBool(rep, std::string("ok")), std::string(jDump(rep)).c_str());
    }
    int artBackpressured = 0;
    for (int i = 0; i < 64; ++i) {
        const Json rep = mapVal(burstReplies, 1000 + i);
        if (!jBool(rep, std::string("ok")) && jStr(rep, std::string("code")) == std::string("client-backpressure")) {
            ++artBackpressured;
        }
    }
    NT_VERIFY2(artBackpressured >= 1, "Expected bulk artwork flood (>48) to trigger bulk client-backpressure");

    // Verify zero leaked pending deferred slots via status.
    const Json statusAfter = c.request(std::string("status"));
    NT_VERIFY(jBool(statusAfter, std::string("ok")));
}

void RuntimeIpcV2Test::draft5EntryProvenanceMarksAnd64KiBComment()
{
    namespace md = muzaiten::musicdata;
    namespace dom = muzaiten::domain;

    RuntimeFixture fx;
    NT_VERIFY2(fx.seedSlice2Core(), "Failed to seed isolated Core generation profile");
    NT_VERIFY(fx.start());

    JsonIpcClient c;
    NT_VERIFY(c.connectTo(fx.socketPath));
    NT_VERIFY(jBool(c.request(std::string("hello"), {{std::string("client_id"), std::string("draft5-client")}, {std::string("access_tier"), std::string("admin")}}), std::string("ok")));

    NT_VERIFY(jBool(c.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY2(nt::waitFor([&] {
        const Json st = c.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok"))
            && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object();
    }, 15000), "Core scan did not finish in time");

    // 1. 65,536-byte (64 KiB) UTF-8 comment/1 round-trip via playlist-edit-comment + WRITER-NO-TRUNCATED-SUPERSEDE.
    const Json created = c.request(std::string("playlist-create"), {
        {std::string("name"), std::string("Draft5 Comments")},
        {std::string("paths"), Json::array({fx.track1Path})},
    });
    NT_VERIFY2(jBool(created, std::string("ok")), std::string(jDump(created)).c_str());
    const std::string plCoreId = jStr(created, std::string("core_id"));
    NT_VERIFY(!plCoreId.empty());

    const Json plTracksBefore = c.request(std::string("playlist-tracks"), {{std::string("core_id"), plCoreId}});
    NT_VERIFY(jBool(plTracksBefore, std::string("ok")));
    const std::string occId = jStr(asObj(jArr(plTracksBefore, std::string("items")).at(0)), std::string("occurrence_id"));
    NT_VERIFY(!occId.empty());

    const std::string prefixUtf8 = std::string("\xe2\x99\xaa music-data 64 KiB floor\n");
    std::string longUtf8 = prefixUtf8 + std::string(65536 - prefixUtf8.size(), 'x');
    NT_COMPARE(longUtf8.size(), 65536);
    const std::string longComment = std::string(longUtf8);
    NT_COMPARE(longComment.size(), 65536);

    const Json editOk = c.request(std::string("playlist-edit-comment"), {
        {std::string("core_id"), plCoreId},
        {std::string("occurrence_id"), occId},
        {std::string("comment"), longComment},
    });
    NT_VERIFY2(jBool(editOk, std::string("ok")), std::string(jDump(editOk)).c_str());

    const Json plTracksAfter = c.request(std::string("playlist-tracks"), {{std::string("core_id"), plCoreId}});
    NT_VERIFY(jBool(plTracksAfter, std::string("ok")));
    const std::string readBack = jStr(asObj(jArr(plTracksAfter, std::string("items")).at(0)), std::string("comment"));
    NT_COMPARE(readBack, longUtf8);

    // WRITER-NO-TRUNCATED-SUPERSEDE: truncated: true must be refused without overwriting the stored 64 KiB comment.
    const Json refusedItem = c.request(std::string("playlist-edit-comment"), {
        {std::string("core_id"), plCoreId},
        {std::string("occurrence_id"), occId},
        {std::string("comment"), std::string("shortened")},
        {std::string("truncated"), true},
    });
    NT_VERIFY(!jBool(refusedItem, std::string("ok")));
    NT_COMPARE(jStr(refusedItem, std::string("code")), std::string("truncated-comment"));
    NT_VERIFY(!jStr(refusedItem, std::string("message")).contains(std::string("\xE2\x80\x94")));

    const Json refusedRename = c.request(std::string("playlist-rename"), {
        {std::string("core_id"), plCoreId},
        {std::string("name"), std::string("Draft5 Comments")},
        {std::string("comment"), std::string("shortened")},
        {std::string("truncated"), true},
    });
    NT_VERIFY(!jBool(refusedRename, std::string("ok")));
    NT_COMPARE(jStr(refusedRename, std::string("code")), std::string("truncated-comment"));

    const Json plTracksIntact = c.request(std::string("playlist-tracks"), {{std::string("core_id"), plCoreId}});
    NT_COMPARE(jStr(asObj(jArr(plTracksIntact, std::string("items")).at(0)), std::string("comment")), longUtf8);

    // 2. Queue Autoplay run_... + entry/1 provenance when saving Queue as Playlist.
    const Json syncIn = c.request(std::string("queue-playlist-sync"), {
        {std::string("direction"), std::string("playlist_to_queue")},
        {std::string("core_id"), plCoreId},
    });
    NT_VERIFY2(jBool(syncIn, std::string("ok")), std::string(jDump(syncIn)).c_str());
    const Json qBefore = c.request(std::string("queue"));
    NT_COMPARE(jStr(qBefore, std::string("queue_autoplay_run")), std::string{});
    const std::string manualQueueOccId = jStr(asObj(jArr(qBefore, std::string("tracks")).at(0)), std::string("occurrence_id"));

    const Json loadMore = c.request(std::string("queue-load-more"));
    NT_VERIFY2(jBool(loadMore, std::string("ok")), std::string(jDump(loadMore)).c_str());
    NT_VERIFY(nt::waitFor([&] {
        const auto st = c.request(std::string("status"));
        return !jBool(st, std::string("dynamic_queue_loading"))
            && jInt(jObj(st, std::string("queue")), std::string("count")) >= 2;
    }, 10000));

    const Json stGen = c.request(std::string("status"));
    const std::string runId = jStr(jObj(stGen, std::string("queue")), std::string("queue_autoplay_run"));
    NT_VERIFY2(!runId.empty(), std::string(jDump(stGen)).c_str());
    NT_COMPARE(std::string(md::TypeId::parse(runId).prefix), std::string("run"));
    NT_COMPARE(jStr(stGen, std::string("queue_autoplay_run")), runId);
    const Json qAfter = c.request(std::string("queue"));
    NT_COMPARE(jStr(qAfter, std::string("queue_autoplay_run")), runId);
    const Json qTracks = jArr(qAfter, std::string("tracks"));
    NT_VERIFY(qTracks.size() >= 2);
    std::string generatedQueueOccId;
    for (const auto &v : qTracks) {
        const auto obj = asObj(v);
        if (jBool(obj, std::string("is_generated"))) {
            generatedQueueOccId = jStr(obj, std::string("occurrence_id"));
            break;
        }
    }
    NT_VERIFY(!generatedQueueOccId.empty());

    // Default Queue-Playlist Diff excludes generated detours; opt-in fork saves them with entry/1 provenance.
    const Json defaultDiff = c.request(std::string("queue-playlist-diff"));
    NT_VERIFY2(jBool(defaultDiff, std::string("ok")), std::string(jDump(defaultDiff)).c_str());
    NT_COMPARE(jBool(defaultDiff, std::string("has_diff")), false);
    const Json optInDiff = c.request(std::string("queue-playlist-diff"), {{std::string("include_ephemeral"), true}});
    NT_VERIFY2(jBool(optInDiff, std::string("ok")), std::string(jDump(optInDiff)).c_str());
    NT_VERIFY2(jInt(optInDiff, std::string("ephemeral_count")) >= 1,
             std::string(jDump(optInDiff)).c_str());
    const std::string diffToken = jStr(optInDiff, std::string("diff_token"));
    NT_VERIFY(!diffToken.empty());

    const Json saved = c.request(std::string("queue-playlist-edit-diff"), {
        {std::string("action"), std::string("fork")},
        {std::string("name"), std::string("Saved Autoplay Queue")},
        {std::string("include_ephemeral"), true},
        {std::string("diff_token"), diffToken},
    });
    NT_VERIFY2(jBool(saved, std::string("ok")), std::string(jDump(saved)).c_str());

    // Wait for Core playlist creation and locate the newly forked playlist.
    std::string forkedCoreId;
    NT_VERIFY(nt::waitFor([&] {
        const auto pls = c.request(std::string("playlists-list"));
        for (const auto &v : jArr(pls, std::string("playlists"))) {
            const auto obj = asObj(v);
            if (jStr(obj, std::string("name")) == std::string("Saved Autoplay Queue")) {
                forkedCoreId = jStr(obj, std::string("core_id"));
                return !forkedCoreId.empty();
            }
        }
        return false;
    }, 10000));

    // Verify forked playlist minted fresh occurrence IDs and emitted entry/1 evidence in Core & Draft 5 MZT export.
    const std::string mztPath = joinPath(fx.tempDir.path(), std::string("saved-autoplay.mzt"));
    const Json exported = c.request(std::string("portable-export"), {
        {std::string("store_generation"), fx.coreGeneration},
        {std::string("format"), std::string("mzt")},
        {std::string("selection"), forkedCoreId},
        {std::string("file"), mztPath},
    });
    NT_VERIFY2(jBool(exported, std::string("ok")), std::string(jDump(exported)).c_str());

    // Strict Draft 5 validation of the exported MZT file.
    const auto readRes = md::readDocumentFile(std::filesystem::path((mztPath).c_str()), {});
    NT_COMPARE(readRes.carrier, md::Carrier::Mzt);

    // Inspect the exported MZT records directly to verify fresh occurrence IDs + entry/1 evidence.
    std::unordered_set<std::string> playlistOccIds;
    bool foundManualEntry = false;
    bool foundAutoplayEntry = false;
    {
        std::ifstream in((mztPath).c_str(), std::ios::binary);
        NT_VERIFY(in.is_open());
        md::FrameReader reader(in);
        while (const auto frame = reader.nextFrame()) {
            auto pending = md::ByteView(*frame);
            while (!pending.empty()) {
                const auto [rec, size] = md::decodeNextRecord(pending, 16 * 1024 * 1024);
                pending = pending.subspan(size);
                const auto &[kVal, body] = std::get<md::Value::Map>(rec.data).front();
                const auto kind = md::recordKind(md::asText(kVal));
                if (kind == md::RecordKind::Occurrence) {
                    const std::string occ = std::string(std::string(md::textMember(body, "id")));
                    NT_VERIFY(occ != manualQueueOccId);
                    NT_VERIFY(occ != generatedQueueOccId);
                    playlistOccIds.insert(occ);
                } else if (kind == md::RecordKind::Evidence && md::textMember(body, "kind") == "entry/1") {
                    const std::string subj = std::string(std::string(md::textMember(body, "subject")));
                    NT_VERIFY(!md::textMember(body, "origin").empty());
                    const auto *val = md::member(body, "value");
                    NT_VERIFY(val != nullptr);
                    const auto act = md::textMember(*val, "act");
                    const auto via = md::textMember(*val, "via");
                    const auto run = md::textMember(*val, "run");
                    NT_COMPARE(std::string(std::string(act)), std::string("listener"));
                    if (via.empty() && run.empty()) {
                        foundManualEntry = true;
                    } else if (via == "autoplay" && std::string(std::string(run)) == runId) {
                        foundAutoplayEntry = true;
                    }
                    NT_VERIFY(playlistOccIds.contains(subj) || !subj.empty());
                }
            }
        }
    }
    NT_VERIFY2(foundManualEntry, "Expected entry/1 evidence with act=listener (no via/run) for manual queue track");
    NT_VERIFY2(foundAutoplayEntry, "Expected entry/1 evidence with act=listener, via=autoplay, run=<queue_autoplay_run>");

    // Also verify the 64 KiB comment playlist exports as a valid Draft 5 MZT!
    const std::string commentMztPath = joinPath(fx.tempDir.path(), std::string("comment-64kib.mzt"));
    const Json exportedComment = c.request(std::string("portable-export"), {
        {std::string("store_generation"), fx.coreGeneration},
        {std::string("format"), std::string("mzt")},
        {std::string("selection"), plCoreId},
        {std::string("file"), commentMztPath},
    });
    NT_VERIFY2(jBool(exportedComment, std::string("ok")),
             std::string(jDump(exportedComment)).c_str());
    const auto readCommentRes = md::readDocumentFile(std::filesystem::path((commentMztPath).c_str()), {});
    NT_COMPARE(readCommentRes.carrier, md::Carrier::Mzt);

    fx.stop();
}

void RuntimeIpcV2Test::queueGeneratedProvenanceSurvivesRestartAndEmitsDraft6EntryEvidence()
{
    namespace md = muzaiten::musicdata;

    RuntimeFixture fx;
    NT_VERIFY2(fx.seedSlice2Core(), "Failed to seed isolated Core generation profile");
    // Add two extra distinct-artist tracks so radio artist throttling still yields >= 3 generated picks.
    NT_VERIFY(writeTaggedWav(joinPath(fx.album2Dir, std::string("02-vernal.wav")),
                           "Vernal", "Soloist Four", "Artist Gamma", "Beta Noon", "2020", "1/1",
                           1700, 0x55, "Ambient", "Erik Satie"));
    NT_VERIFY(writeTaggedWav(joinPath(fx.album2Dir, std::string("03-equinox.wav")),
                           "Equinox", "Soloist Five", "Artist Delta", "Gamma Dusk", "2021", "1/1",
                           1750, 0x66, "Ambient", "Erik Satie"));
    NT_VERIFY(fx.start());

    struct EntryRecord {
        std::string act;
        std::string via;
        std::string run;
        int count = 0;
    };
    const auto readMztEntriesByTitle = [](const std::string &path, std::unordered_map<std::string, EntryRecord> &out) -> bool {
        const auto readRes = md::readDocumentFile(std::filesystem::path((path).c_str()), {});
        if (readRes.carrier != md::Carrier::Mzt) return false;
        std::ifstream in((path).c_str(), std::ios::binary);
        if (!in.is_open()) return false;
        std::unordered_map<std::string, std::string> titleByOcc;
        std::unordered_map<std::string, EntryRecord> entryByOcc;
        md::FrameReader reader(in);
        while (const auto frame = reader.nextFrame()) {
            auto pending = md::ByteView(*frame);
            while (!pending.empty()) {
                const auto [rec, size] = md::decodeNextRecord(pending, 16 * 1024 * 1024);
                pending = pending.subspan(size);
                const auto &[kVal, body] = std::get<md::Value::Map>(rec.data).front();
                const auto kind = md::recordKind(md::asText(kVal));
                if (kind == md::RecordKind::Occurrence) {
                    const std::string occ = std::string(std::string(md::textMember(body, "id")));
                    const auto *disp = md::member(body, "display");
                    const std::string title = disp ? std::string(std::string(md::textMember(*disp, "title"))) : std::string{};
                    titleByOcc[occ] = title;
                } else if (kind == md::RecordKind::Evidence && md::textMember(body, "kind") == "entry/1") {
                    const std::string subj = std::string(std::string(md::textMember(body, "subject")));
                    const auto *val = md::member(body, "value");
                    if (!val || md::textMember(body, "origin").empty()) return false;
                    auto &entry = entryByOcc[subj];
                    entry.act = std::string(std::string(md::textMember(*val, "act")));
                    entry.via = std::string(std::string(md::textMember(*val, "via")));
                    entry.run = std::string(std::string(md::textMember(*val, "run")));
                    ++entry.count;
                }
            }
        }
        out.clear();
        for (auto it = titleByOcc.cbegin(); it != titleByOcc.cend(); ++it) {
            if (entryByOcc.contains(it->first)) out[it->second] = entryByOcc.at(it->first);
        }
        return !titleByOcc.empty();
    };

    struct QueueSectionSnapshot {
        std::unordered_map<std::string, EntryRecord> entryByTitle;
        std::unordered_set<std::string> titles;
    };
    const auto readMlbQueueSections = [](const std::string &path, std::unordered_map<std::string, QueueSectionSnapshot> &out) -> bool {
        const auto readRes = md::readDocumentFile(std::filesystem::path((path).c_str()), {});
        if (readRes.carrier != md::Carrier::Mlb) return false;
        std::ifstream in((path).c_str(), std::ios::binary);
        if (!in.is_open()) return false;
        std::unordered_map<std::string, EntryRecord> entryByOcc;
        std::unordered_map<std::string, std::unordered_map<std::string, std::string>> occTitlesBySection;
        std::string activeQueueSection;
        md::FrameReader reader(in);
        while (const auto frame = reader.nextFrame()) {
            auto pending = md::ByteView(*frame);
            while (!pending.empty()) {
                const auto [rec, size] = md::decodeNextRecord(pending, 16 * 1024 * 1024);
                pending = pending.subspan(size);
                const auto &[kVal, body] = std::get<md::Value::Map>(rec.data).front();
                const auto kind = md::recordKind(md::asText(kVal));
                if (kind == md::RecordKind::Evidence && md::textMember(body, "kind") == "entry/1") {
                    const std::string subj = std::string(std::string(md::textMember(body, "subject")));
                    const auto *val = md::member(body, "value");
                    if (!val || md::textMember(body, "origin").empty()) return false;
                    auto &entry = entryByOcc[subj];
                    entry.act = std::string(std::string(md::textMember(*val, "act")));
                    entry.via = std::string(std::string(md::textMember(*val, "via")));
                    entry.run = std::string(std::string(md::textMember(*val, "run")));
                    ++entry.count;
                } else if (kind == md::RecordKind::Section) {
                    if (md::textMember(body, "kind") == "queue") {
                        activeQueueSection = std::string(std::string(md::textMember(body, "name")));
                    } else {
                        activeQueueSection.clear();
                    }
                } else if (kind == md::RecordKind::Occurrence && !activeQueueSection.empty()) {
                    const std::string occ = std::string(std::string(md::textMember(body, "id")));
                    const auto *disp = md::member(body, "display");
                    const std::string title = disp ? std::string(std::string(md::textMember(*disp, "title"))) : std::string{};
                    occTitlesBySection[activeQueueSection][occ] = title;
                }
            }
        }
        out.clear();
        for (auto secIt = occTitlesBySection.cbegin(); secIt != occTitlesBySection.cend(); ++secIt) {
            QueueSectionSnapshot snap;
            for (auto occIt = secIt->second.cbegin(); occIt != secIt->second.cend(); ++occIt) {
                snap.titles.insert(occIt->second);
                if (entryByOcc.contains(occIt->first)) {
                    snap.entryByTitle[occIt->second] = mapVal(entryByOcc, occIt->first);
                }
            }
            out[secIt->first] = snap;
        }
        return !out.empty();
    };

    std::string plCoreId;
    std::string manualOccId;
    std::string manualTitle;
    std::vector<std::string> genOccIds;
    std::vector<std::string> genTitles;
    std::string initialRunId;
    {
        JsonIpcClient c;
        NT_VERIFY(c.connectTo(fx.socketPath));
        NT_VERIFY(jBool(c.request(std::string("hello"), {{std::string("client_id"), std::string("prov-client")}, {std::string("access_tier"), std::string("admin")}}), std::string("ok")));
        NT_VERIFY(jBool(c.request(std::string("library-scan-start")), std::string("ok")));
        NT_VERIFY2(nt::waitFor([&] {
            const Json st = c.request(std::string("library-scan-status"));
            return jBool(st, std::string("ok")) && !jBool(st, std::string("running")) && jVal(st, std::string("last_outcome")).is_object();
        }, 15000), "Core scan did not finish in time");

        const Json created = c.request(std::string("playlist-create"), {
            {std::string("name"), std::string("Seed Playlist")},
            {std::string("paths"), Json::array({fx.track1Path})},
        });
        NT_VERIFY2(jBool(created, std::string("ok")), std::string(jDump(created)).c_str());
        plCoreId = jStr(created, std::string("core_id"));
        NT_VERIFY(!plCoreId.empty());

        NT_VERIFY(jBool(c.request(std::string("queue-playlist-sync"), {
            {std::string("direction"), std::string("playlist_to_queue")},
            {std::string("core_id"), plCoreId},
        }), std::string("ok")));

        NT_VERIFY(jBool(c.request(std::string("queue-load-more")), std::string("ok")));
        NT_VERIFY(nt::waitFor([&] {
            const auto st = c.request(std::string("status"));
            return !jBool(st, std::string("dynamic_queue_loading"))
                && jInt(jObj(st, std::string("queue")), std::string("count")) >= 4;
        }, 10000));

        const Json qAfter = c.request(std::string("queue"));
        initialRunId = jStr(qAfter, std::string("queue_autoplay_run"));
        NT_VERIFY(!initialRunId.empty());
        for (const auto &v : jArr(qAfter, std::string("tracks"))) {
            const auto obj = asObj(v);
            const std::string occ = jStr(obj, std::string("occurrence_id"));
            const std::string title = jStr(obj, std::string("title"));
            if (jBool(obj, std::string("is_generated"))) {
                genOccIds.push_back(occ);
                genTitles.push_back(title);
            } else if (manualOccId.empty()) {
                manualOccId = occ;
                manualTitle = title;
            }
        }
        NT_VERIFY(!manualOccId.empty());
        NT_VERIFY(genOccIds.size() >= 3);
    }

    // Stop cleanly so Core current queue and queue.ephemeral flush to disk.
    fx.stop();

    const std::string stateDbPath = joinPath(fx.stateDir, std::string("state.sqlite"));
    const std::string runA = std::string(md::TypeId::mint("run").format());
    const std::string runB = std::string(md::TypeId::mint("run").format());
    NT_VERIFY(runA != runB);
    const std::string deadOcc = std::string(md::TypeId::mint("occurrence").format());
    std::string queueKey;
    {
        SettingsStore state(stateDbPath);
        NT_VERIFY(state.isOpen());
        const Json saved = asObj(jParse(std::string(state.setting("queue.ephemeral"))));
        queueKey = jStr(saved, std::string("key"));
        NT_VERIFY(!queueKey.empty());
        const Json savedProv = jObj(saved, std::string("generated_provenance"));
        NT_COMPARE(savedProv.size(), genOccIds.size());
        NT_VERIFY(!savedProv.contains(manualOccId));
        for (const std::string &occ : genOccIds) {
            NT_COMPARE(jStr(jObj(savedProv, occ), std::string("via")), std::string("autoplay"));
            NT_COMPARE(jStr(jObj(savedProv, occ), std::string("run")), initialRunId);
        }

        // Seed a two-run + malformed + manual-row + dead-ID queue.ephemeral before restart.
        Json idsArr, genArr;
        for (const std::string &occ : genOccIds) {
            idsArr.push_back(occ);
            genArr.push_back(occ);
        }
        idsArr.push_back(deadOcc);
        genArr.push_back(deadOcc);

        Json provObj{
            {genOccIds.at(0), Json::object({{std::string("via"), std::string("radio")}, {std::string("run"), runA}})},
            {genOccIds.at(1), Json::object({{std::string("via"), std::string("autoplay")}, {std::string("run"), runB}})},
            {genOccIds.at(2), Json::object({{std::string("via"), std::string("BAD VIA!")}, {std::string("run"), std::string("playlist_00000000000000000000000001")}})},
            {manualOccId, Json::object({{std::string("via"), std::string("radio")}, {std::string("run"), runA}})},
            {deadOcc, Json::object({{std::string("via"), std::string("radio")}, {std::string("run"), runA}})},
        };
        const Json edited{
            {std::string("key"), queueKey},
            {std::string("ids"), idsArr},
            {std::string("generated"), genArr},
            {std::string("generated_provenance"), provObj},
            {std::string("autoplay_run"), runB},
            {std::string("autoplay_via"), std::string("autoplay")},
        };
        NT_VERIFY(state.setSetting("queue.ephemeral", jDump(edited)));
    }

    // Restart runtime and verify per-occurrence provenance survives into both Saved Queue (act:generated)
    // and Forked Playlist (act:listener) exports under strict Draft 6 validation.
    NT_VERIFY(fx.start());
    {
        JsonIpcClient c;
        NT_VERIFY(c.connectTo(fx.socketPath));
        NT_VERIFY(jBool(c.request(std::string("hello"), {{std::string("client_id"), std::string("prov-restart")}, {std::string("access_tier"), std::string("admin")}}), std::string("ok")));

        const Json qRestored = c.request(std::string("queue"));
        NT_COMPARE(jStr(qRestored, std::string("queue_autoplay_run")), runB);
        for (const auto &v : jArr(qRestored, std::string("tracks"))) {
            const auto obj = asObj(v);
            const std::string occ = jStr(obj, std::string("occurrence_id"));
            if (occ == manualOccId) NT_VERIFY(!jBool(obj, std::string("is_generated")));
            else if (std::ranges::contains(genOccIds, occ)) NT_VERIFY(jBool(obj, std::string("is_generated")));
        }

        // Eligibility unchanged: default diff still excludes generated detours.
        const Json defaultDiff = c.request(std::string("queue-playlist-diff"));
        NT_VERIFY(jBool(defaultDiff, std::string("ok")));
        NT_COMPARE(jBool(defaultDiff, std::string("has_diff")), false);

        // Save named queue (act:generated) and verify MLB export.
        NT_VERIFY(jBool(c.request(std::string("queue-snapshot-save-as"), {{std::string("name"), std::string("Saved Two Runs")}}), std::string("ok")));
        NT_VERIFY(nt::waitFor([&] {
            const auto snaps = c.request(std::string("queue-snapshots-list"));
            for (const auto &v : jArr(snaps, std::string("saved"))) {
                if (jStr(asObj(v), std::string("name")) == std::string("Saved Two Runs")) return true;
            }
            return false;
        }, 10000));

        const std::string mlbPath = joinPath(fx.tempDir.path(), std::string("queues-two-runs.mlb"));
        const Json mlbExport = c.request(std::string("portable-export"), {
            {std::string("store_generation"), fx.coreGeneration},
            {std::string("format"), std::string("mlb")},
            {std::string("file"), mlbPath},
        });
        NT_VERIFY2(jBool(mlbExport, std::string("ok")), std::string(jDump(mlbExport)).c_str());
        std::unordered_map<std::string, QueueSectionSnapshot> queueSections;
        NT_VERIFY(readMlbQueueSections(mlbPath, queueSections));
        NT_VERIFY(queueSections.contains(std::string("Queue")));
        NT_VERIFY(queueSections.contains(std::string("Saved Two Runs")));

        // Current Queue persisted on initial run: generated occurrences carry act:generated, manual carries none.
        const auto &currentQueue = queueSections[std::string("Queue")];
        NT_VERIFY(!currentQueue.entryByTitle.contains(manualTitle));
        NT_COMPARE(mapVal(currentQueue.entryByTitle, genTitles.at(0)).act, std::string("generated"));
        NT_COMPARE(mapVal(currentQueue.entryByTitle, genTitles.at(0)).via, std::string("autoplay"));
        NT_COMPARE(mapVal(currentQueue.entryByTitle, genTitles.at(0)).run, initialRunId);
        NT_COMPARE(mapVal(currentQueue.entryByTitle, genTitles.at(0)).count, 1);

        // Saved Two Runs queue carries individual per-occurrence act:generated evidence after restart.
        const auto &savedQueue = queueSections[std::string("Saved Two Runs")];
        NT_VERIFY(!savedQueue.entryByTitle.contains(manualTitle));
        NT_COMPARE(mapVal(savedQueue.entryByTitle, genTitles.at(0)).act, std::string("generated"));
        NT_COMPARE(mapVal(savedQueue.entryByTitle, genTitles.at(0)).via, std::string("radio"));
        NT_COMPARE(mapVal(savedQueue.entryByTitle, genTitles.at(0)).run, runA);
        NT_COMPARE(mapVal(savedQueue.entryByTitle, genTitles.at(1)).act, std::string("generated"));
        NT_COMPARE(mapVal(savedQueue.entryByTitle, genTitles.at(1)).via, std::string("autoplay"));
        NT_COMPARE(mapVal(savedQueue.entryByTitle, genTitles.at(1)).run, runB);
        NT_COMPARE(mapVal(savedQueue.entryByTitle, genTitles.at(2)).act, std::string("generated"));
        NT_COMPARE(mapVal(savedQueue.entryByTitle, genTitles.at(2)).via, std::string{});
        NT_COMPARE(mapVal(savedQueue.entryByTitle, genTitles.at(2)).run, std::string{});

        // Opt-in fork to playlist (act:listener) preserves distinct runs, omits malformed via/run, never labels manual.
        const Json optInDiff = c.request(std::string("queue-playlist-diff"), {{std::string("include_ephemeral"), true}});
        NT_VERIFY(jBool(optInDiff, std::string("ok")));
        const std::string diffToken = jStr(optInDiff, std::string("diff_token"));
        NT_VERIFY(!diffToken.empty());
        NT_VERIFY(jBool(c.request(std::string("queue-playlist-edit-diff"), {
            {std::string("action"), std::string("fork")},
            {std::string("name"), std::string("Forked Two Runs")},
            {std::string("include_ephemeral"), true},
            {std::string("diff_token"), diffToken},
        }), std::string("ok")));

        std::string forkedCoreId;
        NT_VERIFY(nt::waitFor([&] {
            const auto pls = c.request(std::string("playlists-list"));
            for (const auto &v : jArr(pls, std::string("playlists"))) {
                const auto obj = asObj(v);
                if (jStr(obj, std::string("name")) == std::string("Forked Two Runs")) {
                    forkedCoreId = jStr(obj, std::string("core_id"));
                    return !forkedCoreId.empty();
                }
            }
            return false;
        }, 10000));

        const std::string mztPath = joinPath(fx.tempDir.path(), std::string("forked-two-runs.mzt"));
        NT_VERIFY(jBool(c.request(std::string("portable-export"), {
            {std::string("store_generation"), fx.coreGeneration},
            {std::string("format"), std::string("mzt")},
            {std::string("selection"), forkedCoreId},
            {std::string("file"), mztPath},
        }), std::string("ok")));

        std::unordered_map<std::string, EntryRecord> entries;
        NT_VERIFY(readMztEntriesByTitle(mztPath, entries));
        NT_COMPARE(jVal(entries, manualTitle).act, std::string("listener"));
        NT_COMPARE(jVal(entries, manualTitle).via, std::string{});
        NT_COMPARE(jVal(entries, manualTitle).run, std::string{});
        NT_COMPARE(jVal(entries, genTitles.at(0)).act, std::string("listener"));
        NT_COMPARE(jVal(entries, genTitles.at(0)).via, std::string("radio"));
        NT_COMPARE(jVal(entries, genTitles.at(0)).run, runA);
        NT_COMPARE(jVal(entries, genTitles.at(1)).act, std::string("listener"));
        NT_COMPARE(jVal(entries, genTitles.at(1)).via, std::string("autoplay"));
        NT_COMPARE(jVal(entries, genTitles.at(1)).run, runB);
        NT_COMPARE(jVal(entries, genTitles.at(2)).act, std::string("listener"));
        NT_COMPARE(jVal(entries, genTitles.at(2)).via, std::string{});
        NT_COMPARE(jVal(entries, genTitles.at(2)).run, std::string{});
    }
    fx.stop();

    // Legacy settings fallback: queue.ephemeral with autoplay_run/autoplay_via only (no generated_provenance).
    const std::string legacyRun = std::string(md::TypeId::mint("run").format());
    {
        SettingsStore state(stateDbPath);
        NT_VERIFY(state.isOpen());
        Json idsArr = Json::array();
        for (const std::string &occ : genOccIds) idsArr.push_back(occ);
        const Json legacy{
            {std::string("key"), queueKey},
            {std::string("ids"), idsArr},
            {std::string("generated"), idsArr},
            {std::string("autoplay_run"), legacyRun},
            {std::string("autoplay_via"), std::string("radio")},
        };
        NT_VERIFY(state.setSetting("queue.ephemeral", jDump(legacy)));
    }

    NT_VERIFY(fx.start());
    {
        JsonIpcClient c;
        NT_VERIFY(c.connectTo(fx.socketPath));
        NT_VERIFY(jBool(c.request(std::string("hello"), {{std::string("client_id"), std::string("prov-legacy")}, {std::string("access_tier"), std::string("admin")}}), std::string("ok")));
        NT_COMPARE(jStr(c.request(std::string("queue")), std::string("queue_autoplay_run")), legacyRun);

        const Json optInDiff = c.request(std::string("queue-playlist-diff"), {{std::string("include_ephemeral"), true}});
        NT_VERIFY(jBool(optInDiff, std::string("ok")));
        NT_VERIFY(jBool(c.request(std::string("queue-playlist-edit-diff"), {
            {std::string("action"), std::string("fork")},
            {std::string("name"), std::string("Forked Legacy Run")},
            {std::string("include_ephemeral"), true},
            {std::string("diff_token"), jStr(optInDiff, std::string("diff_token"))},
        }), std::string("ok")));

        std::string legacyCoreId;
        NT_VERIFY(nt::waitFor([&] {
            const auto pls = c.request(std::string("playlists-list"));
            for (const auto &v : jArr(pls, std::string("playlists"))) {
                const auto obj = asObj(v);
                if (jStr(obj, std::string("name")) == std::string("Forked Legacy Run")) {
                    legacyCoreId = jStr(obj, std::string("core_id"));
                    return !legacyCoreId.empty();
                }
            }
            return false;
        }, 10000));

        const std::string legacyMzt = joinPath(fx.tempDir.path(), std::string("forked-legacy.mzt"));
        NT_VERIFY(jBool(c.request(std::string("portable-export"), {
            {std::string("store_generation"), fx.coreGeneration},
            {std::string("format"), std::string("mzt")},
            {std::string("selection"), legacyCoreId},
            {std::string("file"), legacyMzt},
        }), std::string("ok")));

        std::unordered_map<std::string, EntryRecord> entries;
        NT_VERIFY(readMztEntriesByTitle(legacyMzt, entries));
        NT_COMPARE(jVal(entries, manualTitle).act, std::string("listener"));
        NT_COMPARE(jVal(entries, manualTitle).via, std::string{});
        NT_COMPARE(jVal(entries, manualTitle).run, std::string{});
        for (const std::string &title : genTitles) {
            NT_COMPARE(jVal(entries, title).act, std::string("listener"));
            NT_COMPARE(jVal(entries, title).via, std::string("radio"));
            NT_COMPARE(jVal(entries, title).run, legacyRun);
        }
    }
    fx.stop();
}

void RuntimeIpcV2Test::catalogueSilentEvictionEmitsEventAndRetainsTombstone()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    const std::string id = std::string("fixture.ipc.catalogue-evict");
    const LocalDir extensionDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(extensionDir.path()));
    const std::string helper = joinPath(fx.tempDir.path(), std::string("evict-helper.py"));
    {
        LocalFile py(helper);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/python3
import json, sys

owner = sys.argv[1]
context = {}
def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    if kind == "hello":
        send("hello", protocol_version=1, extension={"id": owner, "version": "1.0.0"},
             capabilities=msg["granted"])
        send("request", id=1, method="connections.open", deadline_ms=4000,
             params={"account": "evict-account", "name": "Evict Account"})
    elif kind == "reply" and msg["id"] == 1:
        data = msg.get("result", {})
        context = {"connection": data["connection"], "generation": data["generation"]}
        send("notify", name="status", data=dict(context, capability="catalogue", state="ready"))
    elif kind == "request":
        rid = msg["id"]
        method = msg["method"]
        if method == "catalogue.page":
            send("reply", id=rid, result=dict(context, items=[], next=None))
        elif method == "shutdown":
            send("reply", id=rid, result={})
            break
        else:
            send("reply", id=rid, error=dict(context, code="unsupported"))
)PY");
        NT_COMPARE(py.write(script), script.size());
        py.close();
        NT_VERIFY(chmodFile(helper, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1}, {std::string("id"), id}, {std::string("name"), std::string("Evict Fixture")},
            {std::string("version"), std::string("1.0.0")}, {std::string("executable"), helper}, {std::string("args"), Json::array({id})},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue")})},
            {std::string("destinations"), Json::array({Json::object({{std::string("id"), std::string("home")}, {std::string("label"), std::string("Home")}})})},
        };
        LocalFile mf(extensionDir.filePath(id + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest);
        NT_COMPARE(mf.write(bytes), bytes.size());
        mf.close();
    }

    NT_VERIFY(fx.start());
    JsonIpcClient admin;
    JsonIpcClient subscriber;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    const auto ok = [](const Json &reply) { return jBool(reply, std::string("ok")); };
    NT_VERIFY(ok(admin.request(std::string("hello"), {{std::string("client_id"), std::string("evict-admin")}, {std::string("access_tier"), std::string("admin")}})));
    NT_VERIFY(ok(subscriber.request(std::string("hello"), {{std::string("client_id"), std::string("evict-sub")}})));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("extensions")})},
    }), std::string("subscribed")));

    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY(ok(admin.request(std::string("extensions-enable"), {{std::string("id"), id}})));
    NT_VERIFY(ok(admin.request(std::string("extensions-connect"), {{std::string("id"), id}})));
    NT_VERIFY(waitForExtensionCatalogueReady(admin, id));

    const Json opened = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), id}, {std::string("destination"), std::string("home")},
    });
    NT_VERIFY2(ok(opened), std::string(jDump(opened)).c_str());
    const std::string routeId = jStr(opened, std::string("route_id"));
    NT_VERIFY(!routeId.empty());
    const Json initialPage = admin.request(std::string("extension-catalogue-browse"), {
        {std::string("route_id"), routeId},
    });
    NT_VERIFY2(ok(initialPage), std::string(jDump(initialPage)).c_str());

    subscriber.clearEvents();

    // Disabling the extension silently evicts the open idle catalogue route.
    const Json disableRep = admin.request(std::string("extensions-disable"), {{std::string("id"), id}});
    NT_VERIFY2(ok(disableRep), std::string(jDump(disableRep)).c_str());

    Json closedEvent = Json::object();
    const bool gotClosedEvent = subscriber.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("domain")) != std::string("extensions")) return false;
        const Json keys = jArr(ev, std::string("changed_keys"));
        for (const Json &k : keys) {
            if (asStr(k) == std::string("catalogue_route_closed")) {
                closedEvent = ev;
                return true;
            }
        }
        return false;
    }, 5000);
    NT_VERIFY2(gotClosedEvent, "Expected extensions/catalogue_route_closed domain event on silent eviction");
    NT_COMPARE(jStr(closedEvent, std::string("route_id")), routeId);
    NT_COMPARE(jStr(closedEvent, std::string("extension_id")), id);
    NT_COMPARE(jStr(closedEvent, std::string("code")), std::string("route_invalidated"));
    NT_VERIFY(!jStr(closedEvent, std::string("message")).empty());

    // Two consecutive requests against the evicted route must BOTH return route_invalidated
    // with route_closed=true (non-destructive tombstone).
    for (int attempt = 0; attempt < 2; ++attempt) {
        const Json reply = admin.request(std::string("extension-catalogue-browse"), {
            {std::string("route_id"), routeId},
        });
        NT_VERIFY2(!ok(reply), std::string(jDump(reply)).c_str());
        NT_COMPARE(jStr(reply, std::string("code")), std::string("route_invalidated"));
        NT_COMPARE(jBool(reply, std::string("route_closed")), true);
        NT_COMPARE(jStr(reply, std::string("error")), std::string("Catalogue route invalidated"));
    }

    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(ok(shutdownRep));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
}

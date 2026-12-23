"""Exercise extension approval against a running desktop and a synthetic account."""
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import time

sys.path.insert(0, str(Path.cwd() / "tests"))
from check_desktop_control import (
    LegacyCutover,
    build,
    ctl,
    desktop,
    quit_and_verify,
    tests,
    wait_runtime_ready,
)


def wait_for(read):
    end = time.monotonic() + 8
    while time.monotonic() < end:
        result = read()
        if result:
            return result
        time.sleep(.03)
    raise AssertionError(f"Timed out waiting for {read}")


def check(case):
    case.setUp()
    case.prepare("measure")
    selected = case.cutover("confirm")["selected"]
    (case.state / f"recovery-{selected}.json").write_text('{"decision":"declined"}')
    state = case.data / "generations" / selected / "bridge-runtime/state/state.sqlite"
    with sqlite3.connect(state) as db:
        db.execute("INSERT OR REPLACE INTO settings VALUES('extensions/secret-backend','session-memory',1)")
    db.close()
    directory = case.root.parent / "helper"
    directory.mkdir()
    ext = "example.update"
    env = dict(case.selected(), MUZAITEN_EXTENSIONS_PATH=str(directory))
    trace = directory / "events"
    descriptor = directory / "fixture.extension.json"
    manifest = dict(manifest_version=1, id=ext, name="Update fixture", version="1",
                    executable=str(tests / "fixtures/extension_secrets_fixture.py"), protocol_versions=[1],
                    args=[ext, "1", "--bootstrap-slot", "credential", "--trace", str(trace)],
                    capabilities=["connections", "actions"], optional_capabilities=["secrets"],
                    secret_slots=["credential"], actions=[dict(id="fixture", label="Fixture",
                    placement="extensions-menu", input="text")])
    descriptor.write_text(json.dumps(manifest))

    def status():
        return ctl(env, "extensions", "status", ext)["extensions"][0]

    def current():
        return next((c for c in status()["connections"] if c["connected"]), None)

    def action(**params):
        ctl(env, "extensions", "invoke", ext, "fixture", json.dumps(params))

    def events():
        return [json.loads(line) for line in trace.read_text().splitlines()] if trace.exists() else []

    with desktop(env, directory / "desktop.log") as host:
        wait_runtime_ready(env, host)
        assert ctl(env, "extensions", "status")["secret_storage"]["backend"] == "session-memory"
        ctl(env, "extensions", "enable", ext, "--grant", "secrets")
        ctl(env, "extensions", "connect", ext)
        first = wait_for(current)
        wait_for(lambda: any(e["event"] == "secrets.get" and not e["ok"] for e in events()))
        action(op="put", slot="credential", expect="first")
        wait_for(lambda: any(e["event"] == "session-stored" for e in events()))
        action(op="use-secret", expect="first", tag="before")
        wait_for(lambda: any(e["event"] == "session-checked" and e["tag"] == "before" and e["matches"] for e in events()))
        manifest["requires_features"] = ["presentation"]
        descriptor.write_text(json.dumps(manifest))
        assert status()["state"] == "needs-update"
        refusal = ctl(env, "extensions", "update", ext, success=False)
        assert "missing_host_feature" in refusal["error"] and "presentation" in refusal["error"]
        retained, = [c for c in status()["connections"] if not c["retired"]]
        assert retained["connection"] == first["connection"] and retained["generation"] == first["generation"]
        manifest["requires_features"] = ["services"]
        descriptor.write_text(json.dumps(manifest))
        assert status()["update_available"] and status()["capabilities_changed"] is False
        assert "extensions update" in ctl(env, "extensions", "enable", ext, success=False)["error"]
        ctl(env, "extensions", "update", ext)
        migrated = wait_for(lambda: (c if (c := current()) and c["generation"] > first["generation"] else None))
        assert migrated["connection"] == first["connection"] and not status()["update_available"]
        action(op="use-secret", expect="first", tag="feature-update")
        wait_for(lambda: any(e["event"] == "session-checked" and e["tag"] == "feature-update"
                             and e["matches"] for e in events()))
        manifest.update(version="2", args=[ext, "2", *manifest["args"][2:]])
        descriptor.write_text(json.dumps(manifest))
        refused = subprocess.run([build / "muzaiten", "extensions", "enable", ext, "--grant", "secrets"],
                                 env=env, capture_output=True, text=True, timeout=10)
        assert refused.returncode and "extensions update" in refused.stderr, (
            "enable must refuse a pending update and keep the account", refused)
        assert not ctl(env, "extensions", "status", ext)["storage_error"]
        rejected = ctl(env, "extensions", "update", ext, "--grant", "unavailable", success=False)
        assert "capability" in rejected["error"] and current()["connection"] == first["connection"]
        pending = status()
        assert pending["update_available"] and pending["approved_version"] == "1" and pending["version"] == "2", pending
        assert pending["capabilities_changed"] is False, pending
        plain = subprocess.check_output([build / "muzaiten", "extensions", "status", ext], env=env, text=True)
        assert "1 -> 2" in plain and "unchanged" in plain, plain
        ctl(env, "extensions", "update", ext)
        updated = wait_for(lambda: (c if (c := current()) and c["generation"] > migrated["generation"] else None))
        assert updated["connection"] == first["connection"] and not status()["update_available"]
        wait_for(lambda: any(e["launch"] > 1 and e["event"] == "secrets.get" and e["ok"] for e in events()))
        action(op="use-secret", expect="first", tag="after")
        wait_for(lambda: any(e["event"] == "session-checked" and e["tag"] == "after" and e["matches"] for e in events()))
        manifest.update(version="3", args=[ext, "3", *manifest["args"][2:]],
                        optional_capabilities=["secrets", "work.status"])
        descriptor.write_text(json.dumps(manifest))
        assert status()["capabilities_changed"] is True
        reply = subprocess.check_output([build / "muzaiten", "extensions", "update", ext,
                                         "--grant", "work.status", "--json"], env=env, text=True)
        assert json.loads(reply)["accepted"]
        wait_for(lambda: (c := current()) and c["connection"] == first["connection"]
                 and c["generation"] > updated["generation"])
        assert {"secrets", "work.status"} <= set(status()["granted"])
        action(op="delete", slot="credential")
        wait_for(lambda: any(e["event"] == "session-deleted" for e in events()))
        action(op="use-secret", expect="first", tag="expired")
        wait_for(lambda: any(e["event"] == "sign-in-required" and e["tag"] == "expired" for e in events()))
        wait_for(lambda: status()["state"] == "needs-sign-in")
        assert status()["last_error"] == "needs_sign_in"
        quit_and_verify(env, host)


if __name__ == "__main__":
    fixture = LegacyCutover()
    try:
        check(fixture)
    finally:
        fixture.doCleanups()

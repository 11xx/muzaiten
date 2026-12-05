"""Check extension opt-in defaults and local ownership through the desktop CLI."""
from pathlib import Path
import json
import sys
import tempfile

sys.path.insert(0, str(Path.cwd() / "tests"))
from check_desktop_control import EXT, LegacyCutover, ctl, desktop, quit_and_verify

case = LegacyCutover()
try:
    case.setUp()
    case.prepare("measure")
    selected = case.cutover("confirm")["selected"]
    (case.state / f"recovery-{selected}.json").write_text('{"decision":"declined"}')
    local = case.root.parent / "local"
    local.mkdir()
    (local / "helper").write_text("#!/bin/sh\nexit 0\n")
    (local / "helper").chmod(0o700)
    (local / "fixture.extension.json").write_text(json.dumps(dict(
        manifest_version=1, protocol_versions=[1], id=EXT, name="Local fixture",
        executable="helper", version="1", capabilities=[])))
    env = dict(case.selected(), MUZAITEN_EXTENSIONS_PATH=str(local))
    with tempfile.TemporaryDirectory() as root, desktop(env, Path(root) / "desktop.log") as host:
        ctl(env, "startup", "--wait", "runtime_ready", "--timeout", "15000")
        ext = ctl(env, "extensions", "status", EXT)["extensions"][0]
        assert ext["source"] == "local"
        assert ext.get("auto_update") is False, "Local extension must expose its disabled auto-update policy"
        refused = ctl(env, "extensions", "auto-update", EXT, "on", success=False)
        assert "locally managed" in refused["error"], refused
        quit_and_verify(env, host)
finally:
    case.doCleanups()

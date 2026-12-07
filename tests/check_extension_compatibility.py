"""Check compatibility through discovery, approval, the helper pipe and desktop control."""
import json
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path.cwd() / "tests"))
from check_extension_update import LegacyCutover, build, ctl, desktop, quit_and_verify, tests, wait_for


def check(case):
    case.setUp()
    case.prepare("measure")
    selected = case.cutover("confirm")["selected"]
    (case.state / f"recovery-{selected}.json").write_text('{"decision":"declined"}')
    directory = case.root.parent / "helpers"
    directory.mkdir()
    env = dict(case.selected(), MUZAITEN_EXTENSIONS_PATH=str(directory))
    private = "private-account-canary"
    # Every exec leaves a marker before the fixture reads its first message.
    program = directory / "wrapper.py"
    program.write_text(
        "#!/usr/bin/python3\nimport os, pathlib, sys\n"
        "pathlib.Path(sys.argv[1]).touch()\n"
        "os.execv(sys.argv[2], sys.argv[2:])\n")
    program.chmod(0o700)

    def manifest(ext, versions, required, optional):
        content = dict(manifest_version=1, id=ext, name="Compatibility fixture", version="1",
                       executable=str(program), protocol_versions=versions, requires_features=required,
                       optional_features=optional, capabilities=["connections"],
                       args=[str(directory / ext), str(tests / "fixtures/extension_secrets_fixture.py"),
                             ext, "1", "--trace", str(directory / (ext + ".events"))])
        (directory / (ext + ".extension.json")).write_text(json.dumps(content))

    protocol, feature, optional = "example.protocol", "example.feature", "example.optional"
    manifest(protocol, [2], [], [])
    manifest(feature, [1], [private], [])
    manifest(optional, [2, 1], ["services"], [private])

    def status(ext):
        return ctl(env, "extensions", "status", ext)["extensions"][0]

    with desktop(env, directory / "desktop.log") as host:
        ctl(env, "startup", "--wait", "runtime_ready", "--timeout", "15000")
        for ext, reason, missing in ((protocol, "unsupported_protocol", ["protocol-2"]),
                                     (feature, "missing_host_feature", ["unknown-feature"])):
            row = status(ext)
            assert row["state"] == "needs-update", (ext, row["state"], row["last_error"])
            problem = {"reason": reason, "missing": missing}
            assert row["compatibility"] == problem and private not in json.dumps(row), row
            for verb in ("enable", "update"):
                error = ctl(env, "extensions", verb, ext, success=False)["error"]
                assert reason in error and missing[0] in error and private not in error, error
            ctl(env, "extensions", "connect", ext, success=False)
            plain = subprocess.check_output([build / "muzaiten", "extensions", "status", ext], env=env, text=True)
            assert all(word in plain for word in ("needs-update", reason, *missing)) and private not in plain
            ui = ctl(env, "ui", "state")
            assert {"code": "needs-update", "extension": ext, **problem} in ui["banners"], ui
            assert private not in json.dumps(ui)
            assert not (directory / ext).exists()
        assert status(optional)["state"] == "disabled"
        ctl(env, "extensions", "enable", optional)
        ctl(env, "extensions", "connect", optional)
        wait_for(lambda: any(c["connected"] for c in status(optional)["connections"]))
        events = [json.loads(line) for line in (directory / (optional + ".events")).read_text().splitlines()]
        hello = next(e for e in events if e["event"] == "hello")
        assert hello["protocol_versions"] == [1] and hello["features"] == ["services"], hello
        assert set(hello["host_features"]) == {"stream-transport", "streaming-capacity", "prefetch", "services", "activation-check"}
        assert private not in json.dumps(hello)
        print("Both incompatible helpers stayed unexecuted. The compatible helper connected with services only.")
        quit_and_verify(env, host)


if __name__ == "__main__":
    fixture = LegacyCutover()
    try:
        check(fixture)
    finally:
        fixture.doCleanups()

"""Run extension tests on a fresh, non-activating bus and private roots."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time


SERVICE = "org.freedesktop.secrets"
SENTINELS = ("synthetic-credential-fixture", "synthetic-vault-passphrase",
             "synthetic-scrobble-alpha-rotated", "synthetic-scrobble-beta",
             "synthetic-scrobble-lastfm-fresh")
ENCODED_SENTINELS = tuple(text.encode(encoding) for text in SENTINELS
                          for encoding in ("utf-8", "utf-16-le", "utf-16-be"))
PASSWORD = b"synthetic-disposable-collection\n"


def bus(method, *args):
    return subprocess.run(
        ["gdbus", "call", "--session", "--dest", "org.freedesktop.DBus",
         "--object-path", "/org/freedesktop/DBus", "--method", "org.freedesktop.DBus." + method, *args],
        capture_output=True, timeout=5, check=True,
    ).stdout


def child_env(fixture, root, **extra):
    address = os.environ["DBUS_SESSION_BUS_ADDRESS"].split(",", 1)[0]
    return {**os.environ, "MUZAITEN_SECRETS_TEST_BUS": address, "MUZAITEN_STATE_ROOT": str(root),
            "MUZAITEN_SECRETS_FIXTURE": fixture, **extra}


def contains_sentinel(data):
    return any(marker in data for marker in ENCODED_SENTINELS)


def check_result(output, result, expected):
    if contains_sentinel(output):
        raise RuntimeError("synthetic secret appeared in captured output")
    sys.stdout.buffer.write(output)
    sys.stdout.buffer.flush()
    if result != expected:
        raise RuntimeError("test process failed")


def child(binary, fixture, case, root, *, expected=0, **extra):
    try:
        process = subprocess.run(
            [binary, case], env=child_env(fixture, root, **extra),
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=85,
        )
    except subprocess.TimeoutExpired as error:
        output = error.stdout or b""
        if not contains_sentinel(output):
            sys.stdout.buffer.write(output)
            sys.stdout.buffer.flush()
        raise RuntimeError("credential test process timed out") from None
    check_result(process.stdout, process.returncode, expected)


def check_private_files(root):
    artifacts = [p for p in root.rglob("*") if p.is_file() and not p.is_symlink()]
    leaks = sum(contains_sentinel(p.read_bytes()) for p in artifacts)
    print(f"Private artifact predicate: {len(artifacts)} files, {leaks} sentinel hits")
    if leaks:
        raise RuntimeError("synthetic secret appeared in private storage")


def keyring_run(binary, fixture, case, root, **extra):
    if bus("NameHasOwner", SERVICE) != b"(false,)\n":
        raise RuntimeError("private bus already has a Secret Service owner")
    daemon = subprocess.Popen(
        ["gnome-keyring-daemon", "--foreground", "--unlock", "--components=secrets",
         "--control-directory", os.environ["XDG_RUNTIME_DIR"] + "/keyring"],
        stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    try:
        daemon.stdin.write(PASSWORD)
        daemon.stdin.close()
        # The daemon's control socket is private. Wait only for its bus ownership.
        deadline = time.monotonic() + 5
        while bus("NameHasOwner", SERVICE) == b"(false,)\n":
            if daemon.poll() is not None or time.monotonic() > deadline:
                raise RuntimeError("the disposable Secret Service did not start")
            time.sleep(0.025)
        expected = f"(uint32 {daemon.pid},)\n".encode()
        if bus("GetConnectionUnixProcessID", SERVICE) != expected:
            raise RuntimeError("the owner on this bus is not the disposable daemon")
        child(binary, fixture, case, root, **extra)
    finally:
        daemon.terminate()
        try:
            daemon.wait(timeout=5)
        except subprocess.TimeoutExpired:
            daemon.kill()
            daemon.wait(timeout=5)


def competing_writes(binary, fixture, root):
    root.mkdir(mode=0o700)
    child(binary, fixture, "createProbe", root)
    writers = [subprocess.Popen([binary, case], env=child_env(fixture, root),
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
               for case in ("competeFirst", "competeSecond")]
    try:
        deadline = time.monotonic() + 8
        while not all((root / name).is_file() for name in ("first", "second")):
            if time.monotonic() > deadline or any(p.poll() is not None for p in writers):
                raise RuntimeError("competing writers did not reach their barrier")
            time.sleep(0.02)
        (root / "start").touch()
        for writer in writers:
            output, _ = writer.communicate(timeout=10)
            check_result(output, writer.returncode, 0)
    finally:
        for writer in writers:
            if writer.poll() is None:
                writer.kill()
                writer.wait()
    child(binary, fixture, "killBeforePublish", root, expected=42)
    pending = list((root / "extension-credentials").glob(".pending-*"))
    if len(pending) != 1 or pending[0].stat().st_mode & 0o077:
        raise RuntimeError("the interrupted write did not leave a private unpublished replacement")
    child(binary, fixture, "checkCompetingWrites", root)


def vault_run(binary, fixture, root, app):
    app.mkdir(mode=0o700)
    alias = root / "alias"
    alias.symlink_to(app, target_is_directory=True)
    child(binary, fixture, "vaultWrite", alias)
    vault = app / "state/extension-credentials/vault"
    if vault.stat().st_mode & 0o077 or vault.parent.stat().st_mode & 0o077:
        raise RuntimeError("application vault permissions are too broad")
    original = vault.read_bytes()
    clone = root / "clone"
    shutil.copytree(app, clone)
    child(binary, fixture, "vaultRefuses", clone, MUZAITEN_VAULT_EXPECTED_STATE="wrong-profile")
    for modified, state in (
        (original[:12], "damaged"),
        (original[:8] + b"\xff" * 4 + original[12:], "unsupported"),
        (original[:16] + b"\xff" * 4 + original[20:], "unsupported"),
        (original[:16] + b"\x00" * 4 + original[20:], "unsupported"),
        (original[:-1] + bytes([original[-1] ^ 1]), "damaged"),
        (original + b"\x00" * (5 * 1024 * 1024), "damaged"),
    ):
        vault.write_bytes(modified)
        child(binary, fixture, "vaultRefuses", app, MUZAITEN_VAULT_EXPECTED_STATE=state)
        if vault.read_bytes() != modified:
            raise RuntimeError("failed unlock changed the original file")
    target = root / "foreign"
    vault.rename(target)
    vault.symlink_to(target)
    child(binary, fixture, "vaultRefuses", app, MUZAITEN_VAULT_EXPECTED_STATE="damaged")
    if not vault.is_symlink() or target.read_bytes() != modified:
        raise RuntimeError("the linked vault was touched")
    vault.unlink()
    target.rename(vault)
    vault.write_bytes(original)
    child(binary, fixture, "vaultReopen", app)
    child(binary, fixture, "vaultAfterDelete", app)
    child(binary, fixture, "sessionToVault", root / "session-copy")
    competing_writes(binary, fixture, root / "file-probe")
    perm_root = root / "perm-probe"
    perm_root.mkdir(mode=0o700)
    child(binary, fixture, "stateDirPermissionsAndVault", perm_root)
    notify_root = root / "notify-probe"
    notify_root.mkdir(mode=0o700)
    child(binary, fixture, "openVaultNotifications", notify_root)


def inside(binary, fixture, kind, preload, root):
    root = Path(root)
    if os.environ.get("DBUS_SESSION_BUS_ADDRESS", "").split(",", 1)[0] != f"unix:path={root}/session-bus":
        raise RuntimeError("refusing the credential test outside its private bus")
    app = root / "app"
    if kind == "memory":
        child(binary, fixture, "retiredCredentials", app)
        child(binary, fixture, "startupCredentialCleanup", root / "legacy")
    elif kind == "fake":
        child(binary, fixture, "keyringFaults", app)
        child(binary, fixture, "retainedAfterFaults", app)
        child(binary, fixture, "volatileKeyringProbe", root / "volatile")
        child(binary, fixture, "hostFailedDisconnectAndRemovalRestorePermit", root / "permit-restore")
        child(binary, fixture, "ordinaryLastFmDrawerPlaceholdersAndFrontendHygiene", root / "lastfm-drawer")
        child(binary, fixture, "ordinaryEnvironmentOnlyListenBrainzDisconnectDialog", root / "env-only-dialog")
        child(binary, fixture, "confirmedOfflineDisconnectRetiresStaleHttpFailure", root / "offline-disconnect-retire")
        child(binary, fixture, "removalHistoryFailureRetiresInFlightStaleHttp401", root / "removal-history-retire")
        child(binary, fixture, "singleDestinationToggleViaSetScrobbleDestinationsPreservesInFlight", root / "single-dest-toggle")
        child(binary, fixture, "deniedKeyringReadPreservesInFlightReceiptAcrossBothScrobblers", root / "denied-retry-preserve")
    elif kind == "host-removal":
        keyring_run(binary, fixture, "hostRemovalSurvivesClose", app, LD_PRELOAD=preload,
                    MUZAITEN_TEST_KEYRING_DELETE_GATE=str(root))
        child(binary, fixture, "hostRemovalWaitsForAcceptedHistory", root / "queued")
    elif kind in {"host-vault", "host-keyring"}:
        from fixtures.scrobble_transport import transport

        with transport(root) as proxy:
            if kind == "host-vault":
                if bus("NameHasOwner", SERVICE) != b"(false,)\n":
                    raise RuntimeError("host vault test requires no Secret Service")
                child(binary, fixture, "hostVaultWrite", app, **proxy)
                child(binary, fixture, "hostVaultReopen", app, **proxy)
            else:
                keyring_run(binary, fixture, "hostKeyringWrite", app, LD_PRELOAD=preload,
                            MUZAITEN_TEST_FAIL_KEYRING_REREAD="1", **proxy)
                keyring_run(binary, fixture, "hostKeyringRetry", app, **proxy)
                keyring_run(binary, fixture, "hostKeyringReopen", app, **proxy)
                uncertain = root / "uncertain"
                keyring_run(binary, fixture, "hostKeyringWrite", uncertain, LD_PRELOAD=preload,
                            MUZAITEN_TEST_UNCERTAIN_KEYRING_WRITE="1", **proxy)
                keyring_run(binary, fixture, "hostKeyringRetry", uncertain, MUZAITEN_KEYRING_BASELINE_REQUESTS="1", **proxy)
    elif kind == "vault":
        if bus("NameHasOwner", SERVICE) != b"(false,)\n":
            raise RuntimeError("vault test requires the complete absence of Secret Service")
        vault_run(binary, fixture, root, app)
    else:
        app.mkdir()
        alias = root / "profile-alias"
        alias.symlink_to(app, target_is_directory=True)
        keyring_run(binary, fixture, "writeDurable", alias)
        clone = root / "clone"
        shutil.copytree(app, clone)
        keyring_run(binary, fixture, "clonedProfile", clone)
        keyring_run(binary, fixture, "reopenDurable", app)
        transfer = root / "transfer"
        keyring_run(binary, fixture, "migrateKeyring", transfer, LD_PRELOAD=preload)
        keyring_run(binary, fixture, "retryKeyringMigration", transfer)
    check_private_files(root)


def main():
    if sys.argv[1] == "--inside":
        inside(*sys.argv[2:])
        return 0
    binary, fixture, kind, preload = sys.argv[1:]
    if kind in {"daemon", "host-keyring", "host-removal"} and not shutil.which("gnome-keyring-daemon", path="/usr/bin:/bin"):
        print("gnome-keyring-daemon is required for the disposable persistent-keyring test")
        return 77
    with tempfile.TemporaryDirectory(prefix="muz-s-", dir=os.environ.get("MUZAITEN_SECRETS_TEST_TMPDIR")) as directory:
        root = Path(directory)
        bus_config = root / "bus.conf"
        bus_config.write_text(f"""<!DOCTYPE busconfig PUBLIC
          "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
          "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
          <busconfig>
            <type>session</type><listen>unix:path={root}/session-bus</listen><auth>EXTERNAL</auth>
            <policy context="default"><allow send_destination="*"/><allow receive_sender="*"/>
            <allow own="*"/></policy>
          </busconfig>""")
        # An allowlist drops desktop sockets, existing buses and keyring controls.
        env = {"PATH": "/usr/bin:/bin", "LANG": "C.UTF-8", "QT_QPA_PLATFORM": "offscreen", "PYTHONDONTWRITEBYTECODE": "1"}
        for key, subdir in {"HOME": "home", "XDG_CONFIG_HOME": "config", "XDG_CACHE_HOME": "cache",
                            "XDG_DATA_HOME": "data", "XDG_STATE_HOME": "state",
                            "XDG_RUNTIME_DIR": "runtime"}.items():
            path = root / subdir
            path.mkdir(mode=0o700)
            env[key] = str(path)
        env["XDG_DATA_DIRS"] = str(root / "data")
        env["XDG_CONFIG_DIRS"] = str(root / "config")
        return subprocess.run(
            ["dbus-run-session", "--config-file=" + str(bus_config), "--",
             sys.executable, __file__, "--inside", binary, fixture, kind, preload, directory],
            env=env, timeout=220,
        ).returncode


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as error:
        print("Private extension secret test failed:", type(error).__name__, file=sys.stderr)
        if type(error) is RuntimeError:
            print(error, file=sys.stderr)
        sys.exit(1)

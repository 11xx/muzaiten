"""Exercise startup diagnostics against isolated essential stores."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import sqlite3
import stat
import subprocess
import sys
import tempfile
import time
import unittest

APP = Path(sys.argv.pop(1)).resolve()
CTL = APP.with_name("muzaitenctl")
CONTRACT = Path(__file__).resolve().parent / "musicdata/contract.tar.gz"
STORES = {"library": "data/library.sqlite", "playlists": "data/playlists.sqlite",
          "state": "state/state.sqlite", "history": "data/history.sqlite"}

sys.path.insert(0, str(Path(__file__).resolve().parent / "bridge"))
import legacy_fixture


class StartupStorageTest(unittest.TestCase):
    def run_app(self, root, check=False):
        env = {k: v for k, v in os.environ.items() if not k.startswith("MUZAITEN_")}
        env.update(QT_QPA_PLATFORM="offscreen", MUZAITEN_STATE_ROOT=str(root), MUZAITEN_DEMO_SILENT_AUDIO="1")
        args = [str(APP)] + (["--check-storage"] if check else [])
        result = subprocess.run(args, env=env, capture_output=True, text=True, timeout=15)
        reports = [json.loads(line) for line in (result.stdout + result.stderr).splitlines() if line.startswith('{')]
        self.assertTrue(reports, result.stderr)
        return result, reports[-1]

    def test_corrupt_required_store_blocks_startup_before_other_stores(self):
        for name, relative in STORES.items():
            with self.subTest(store=name), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                path = root / relative
                path.parent.mkdir(parents=True)
                path.write_bytes(b"invalid SQLite database")
                result, report = self.run_app(root)
                self.assertEqual(result.returncode, 2)
                self.assertEqual(report["code"], "storage_unavailable")
                self.assertTrue(any(i["store"] == name and i["required"] for i in report["issues"]))
                self.assertEqual(path.read_bytes(), b"invalid SQLite database")
                self.assertEqual({p.relative_to(root).as_posix() for p in root.rglob("*.sqlite")}, {relative})

    def test_timing_records_hide_refused_profile_paths(self):
        with tempfile.TemporaryDirectory(prefix="private-startup-fixture-") as tmp:
            library = Path(tmp) / STORES["library"]
            library.parent.mkdir()
            library.write_bytes(b"invalid SQLite database")
            env = dict(os.environ, MUZAITEN_STATE_ROOT=tmp, MUZAITEN_STARTUP_TIMING="1")
            env.pop("MUZAITEN_START_NS", None)
            result = subprocess.run([APP], env=env, capture_output=True, text=True, timeout=15)
            self.assertEqual(result.returncode, 2)
            self.assertNotIn(tmp, result.stderr)
            records = result.stderr.splitlines()
            self.assertEqual(records[0], "startup exec_origin 0.000 1")
            self.assertTrue(any(row.startswith("startup preflight_library ") and row.endswith(" 0") for row in records))
            for row in records:
                self.assertRegex(row, r"^startup [a-z_]+ [0-9]+\.[0-9]{3} [01]$")

    def test_newer_formats_are_rejected_and_not_rewritten(self):
        for name, relative in STORES.items():
            with self.subTest(store=name), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                path = root / relative
                path.parent.mkdir(parents=True)
                with sqlite3.connect(path) as db:
                    if name in ("library", "playlists"):
                        db.execute("CREATE TABLE schema_migrations(version INTEGER, applied_at TEXT)")
                        db.execute("INSERT INTO schema_migrations VALUES (999, 'fixture')")
                    else:
                        db.execute("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)")
                        db.execute("INSERT INTO meta VALUES ('schemaVersion', '999')")
                result, report = self.run_app(root)
                self.assertEqual(result.returncode, 2)
                self.assertIn("Unsupported schema version", report["issues"][0]["error"])
                with sqlite3.connect(path) as db:
                    value = db.execute("SELECT MAX(version) FROM schema_migrations" if name in ("library", "playlists")
                                       else "SELECT value FROM meta WHERE key='schemaVersion'").fetchone()[0]
                    self.assertEqual(str(value), "999")

    def test_optional_corruption_is_degraded_not_fatal(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path = root / "cache/artwork.sqlite"
            path.parent.mkdir(parents=True)
            path.write_bytes(b"bad cache")
            result, report = self.run_app(root, check=True)
            self.assertEqual(result.returncode, 0)
            self.assertEqual(report["code"], "degraded")
            self.assertFalse(report["issues"][0]["required"])

    def test_bad_parent_and_retry(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "data").write_text("not a directory")
            result, _ = self.run_app(root, check=True)
            self.assertEqual(result.returncode, 2)
            (root / "data").unlink()
            result, report = self.run_app(root, check=True)
            self.assertEqual(result.returncode, 0)
            self.assertTrue(report["ok"])
            self.assertFalse(list(root.rglob("*.sqlite")))

    def test_newer_artwork_schema_is_optional_and_preserved(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path = root / "cache/artwork.sqlite"
            path.parent.mkdir(parents=True)
            with sqlite3.connect(path) as db:
                db.execute("CREATE TABLE artwork_blobs(cache_key TEXT, data BLOB)")
                db.execute("PRAGMA user_version=9")
            original = path.read_bytes()
            result, report = self.run_app(root, check=True)
            self.assertEqual(result.returncode, 0)
            self.assertEqual(report["code"], "degraded")
            issue = next(i for i in report["issues"] if i["store"] == "artwork")
            self.assertFalse(issue["required"])
            self.assertIn("Unsupported artwork cache schema version", issue["error"])
            self.assertEqual(path.read_bytes(), original)

    def test_optional_cache_failure_still_captures(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cache = root / "cache/artwork.sqlite"
            cache.parent.mkdir(parents=True)
            cache.write_bytes(b"unavailable cache")
            env = {k: v for k, v in os.environ.items() if not k.startswith("MUZAITEN_")}
            env.update(QT_QPA_PLATFORM="offscreen", MUZAITEN_STATE_ROOT=str(root))
            result = subprocess.run([str(APP), "--demo-screens", str(root / "images"), "--demo-theme", "light",
                                     "--demo-size", "640x480", "--demo-file-explorer-system-path", str(root)],
                                    env=env, capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("cache", result.stderr.lower())
            self.assertEqual(len(list((root / "images").rglob("*.png"))), 6)
            self.assertEqual(cache.read_bytes(), b"unavailable cache")

    def test_readonly_required_file(self):
        if os.geteuid() == 0:
            self.skipTest("root bypasses permissions")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path = root / "data/library.sqlite"
            path.parent.mkdir(parents=True)
            with sqlite3.connect(path):
                pass
            path.chmod(0o400)
            result, report = self.run_app(root)
            self.assertEqual(result.returncode, 2)
            self.assertEqual(report["issues"][0]["store"], "library")

    def test_nested_missing_overrides_are_private_and_ready(self):
        base_env = {k: v for k, v in os.environ.items() if not k.startswith("MUZAITEN_")}
        base_env.update(QT_QPA_PLATFORM="offscreen", MUZAITEN_DEMO_SILENT_AUDIO="1")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for kind in ("DATA", "STATE", "CACHE", "CONFIG"):
                base_env[f"XDG_{kind}_HOME"] = str(root / f"xdg-{kind.lower()}")

            # Data nested under missing state override (data is created first during --check-storage).
            nested_state = root / "nested-state"
            data_in_state = nested_state / "data"
            result = subprocess.run(
                [str(APP), "--check-storage", "--state-dir", str(nested_state), "--data-dir", str(data_in_state)],
                env=base_env, capture_output=True, text=True, timeout=15, umask=0o002,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            report = json.loads(result.stdout.strip().splitlines()[-1])
            self.assertEqual(report["code"], "ready")
            self.assertEqual(stat.S_IMODE(nested_state.stat().st_mode), 0o700)
            self.assertEqual(stat.S_IMODE(data_in_state.stat().st_mode), 0o700)

            # State nested under missing data override.
            nested_data = root / "nested-data"
            state_in_data = nested_data / "state"
            result = subprocess.run(
                [str(APP), "--check-storage", "--data-dir", str(nested_data), "--state-dir", str(state_in_data)],
                env=base_env, capture_output=True, text=True, timeout=15, umask=0o002,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            report = json.loads(result.stdout.strip().splitlines()[-1])
            self.assertEqual(report["code"], "ready")
            self.assertEqual(stat.S_IMODE(nested_data.stat().st_mode), 0o700)
            self.assertEqual(stat.S_IMODE(state_in_data.stat().st_mode), 0o700)

            # Pre-existing shared 02775 data override keeps 02775 while nested missing state gets owner-only permissions.
            # Exercise both the default tempdir and the build filesystem (for example tmpfs and Btrfs).
            probe_parents = [None]
            if os.access(APP.parent, os.W_OK):
                probe_parents.append(APP.parent)
            for parent_dir in probe_parents:
                with self.subTest(parent=str(parent_dir or "default")), tempfile.TemporaryDirectory(dir=parent_dir) as sgid_tmp:
                    shared_data = Path(sgid_tmp) / "shared-data"
                    shared_data.mkdir(mode=0o775)
                    shared_data.chmod(0o2775)
                    nested_child_state = shared_data / "state"
                    result = subprocess.run(
                        [str(APP), "--check-storage", "--data-dir", str(shared_data), "--state-dir", str(nested_child_state)],
                        env=base_env, capture_output=True, text=True, timeout=15, umask=0o002,
                    )
                    self.assertEqual(result.returncode, 0, result.stderr)
                    report = json.loads(result.stdout.strip().splitlines()[-1])
                    self.assertEqual(report["code"], "ready")
                    self.assertEqual(stat.S_IMODE(shared_data.stat().st_mode), 0o2775)
                    child_mode = stat.S_IMODE(nested_child_state.stat().st_mode)
                    self.assertEqual(child_mode & 0o077, 0)
                    self.assertEqual(child_mode & 0o700, 0o700)

            # Nested missing overrides across a stable symlink alias create both paths privately under umask 0002.
            alias_real = root / "alias-real"
            alias_link = root / "alias-link"
            alias_real.mkdir(mode=0o700)
            alias_link.symlink_to(alias_real, target_is_directory=True)
            for label, state_arg, data_arg, real_state, real_data in (
                ("state-alias-data-real", alias_link / "s1", alias_real / "s1/data", alias_real / "s1", alias_real / "s1/data"),
                ("state-real-data-alias", alias_real / "s2", alias_link / "s2/data", alias_real / "s2", alias_real / "s2/data"),
            ):
                with self.subTest(alias=label):
                    result = subprocess.run(
                        [str(APP), "--check-storage", "--state-dir", str(state_arg), "--data-dir", str(data_arg)],
                        env=base_env, capture_output=True, text=True, timeout=15, umask=0o002,
                    )
                    self.assertEqual(result.returncode, 0, result.stderr)
                    report = json.loads(result.stdout.strip().splitlines()[-1])
                    self.assertEqual(report["code"], "ready")
                    for created in (real_state, real_data):
                        mode = stat.S_IMODE(created.stat().st_mode)
                        self.assertEqual(mode & 0o077, 0)
                        self.assertEqual(mode & 0o700, 0o700)

    def test_explicit_override_sharing_default_managed_dir_preserves_mode(self):
        base_env = {k: v for k, v in os.environ.items() if not k.startswith("MUZAITEN_")}
        base_env.update(QT_QPA_PLATFORM="offscreen", MUZAITEN_DEMO_SILENT_AUDIO="1")
        for use_symlink in (False, True):
            with self.subTest(use_symlink=use_symlink), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                env = dict(base_env)
                for kind in ("DATA", "STATE", "CACHE", "CONFIG"):
                    env[f"XDG_{kind}_HOME"] = str(root / f"xdg-{kind.lower()}")
                default_state = root / "xdg-state/muzaiten"
                default_state.parent.mkdir(parents=True)
                default_state.mkdir(mode=0o775)
                default_state.chmod(0o2775)
                default_data = root / "xdg-data/muzaiten"
                default_data.parent.mkdir(parents=True)
                default_data.mkdir(mode=0o775)
                default_data.chmod(0o775)

                cache_arg = default_state
                if use_symlink:
                    cache_arg = root / "cache-alias"
                    cache_arg.symlink_to(default_state, target_is_directory=True)

                result = subprocess.run(
                    [str(APP), "--check-storage", "--cache-dir", str(cache_arg)],
                    env=env, capture_output=True, text=True, timeout=15, umask=0o002,
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                report = json.loads(result.stdout.strip().splitlines()[-1])
                self.assertEqual(report["code"], "ready")
                self.assertEqual(stat.S_IMODE(default_state.stat().st_mode), 0o2775)
                self.assertEqual(stat.S_IMODE(default_data.stat().st_mode), 0o700)

    def test_unreadable_managed_cache_dir_repairs_mode(self):
        if os.geteuid() == 0:
            self.skipTest("root bypasses permissions")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cache = root / "cache"
            cache.mkdir(mode=0o700)
            cache.chmod(0o330)
            try:
                result, report = self.run_app(root, check=True)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(report["code"], "ready")
                self.assertEqual(stat.S_IMODE(cache.stat().st_mode), 0o300)
            finally:
                cache.chmod(0o700)

    def test_failed_managed_config_repair_reports_degraded_once(self):
        if os.geteuid() == 0:
            self.skipTest("root bypasses permissions")
        if shutil.which("bwrap") is None:
            self.skipTest("bwrap is required for read-only mount verification")
        base_env = {k: v for k, v in os.environ.items() if not k.startswith("MUZAITEN_")}
        base_env.update(QT_QPA_PLATFORM="offscreen", MUZAITEN_DEMO_SILENT_AUDIO="1")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            env = dict(base_env)
            for kind in ("DATA", "STATE", "CACHE", "CONFIG"):
                env[f"XDG_{kind}_HOME"] = str(root / f"xdg-{kind.lower()}")
            run_dir = root / "run"
            run_dir.mkdir(mode=0o700)
            env["XDG_RUNTIME_DIR"] = str(run_dir)
            env["TMPDIR"] = str(root)
            config_dir = root / "xdg-config/muzaiten"
            config_dir.parent.mkdir(parents=True)
            config_dir.mkdir(mode=0o700)
            config_dir.chmod(0o330)
            try:
                ro_cmd = [
                    "bwrap", "--ro-bind", "/", "/", "--dev", "/dev", "--proc", "/proc",
                    "--bind", str(root), str(root),
                    "--ro-bind", str(config_dir), str(config_dir),
                    "--", str(APP), "--check-storage",
                ]
                result = subprocess.run(ro_cmd, env=env, capture_output=True, text=True, timeout=15)
                self.assertEqual(result.returncode, 0, result.stderr)
                report = json.loads(result.stdout.strip().splitlines()[-1])
                self.assertTrue(report["ok"])
                self.assertEqual(report["code"], "degraded")
                self.assertEqual(len(report["issues"]), 1, report)
                issue = report["issues"][0]
                self.assertEqual(issue["store"], "config")
                self.assertEqual(issue["path"], str(config_dir))
                self.assertFalse(issue["required"])
                self.assertIn("Could not tighten storage directory permissions", issue["error"])
                self.assertEqual(stat.S_IMODE(config_dir.stat().st_mode), 0o330)

                # Positive control: on a writable mount, the same 0330 managed config directory repairs to 0300.
                writable = subprocess.run(
                    [str(APP), "--check-storage"], env=env, capture_output=True, text=True, timeout=15,
                )
                self.assertEqual(writable.returncode, 0, writable.stderr)
                writable_report = json.loads(writable.stdout.strip().splitlines()[-1])
                self.assertEqual(writable_report["code"], "ready")
                self.assertEqual(writable_report["issues"], [])
                self.assertEqual(stat.S_IMODE(config_dir.stat().st_mode), 0o300)
            finally:
                config_dir.chmod(0o700)

    def _clean_env(self, root):
        env = {k: v for k, v in os.environ.items() if not k.startswith("MUZAITEN_")}
        for kind in ("DATA", "STATE", "CACHE", "CONFIG"):
            env[f"XDG_{kind}_HOME"] = str(root / f"xdg-{kind.lower()}")
        run_dir = root / "run"
        run_dir.mkdir(mode=0o700, exist_ok=True)
        env.update(
            QT_QPA_PLATFORM="offscreen",
            MUZAITEN_DEMO_SILENT_AUDIO="1",
            XDG_RUNTIME_DIR=str(run_dir),
            TMPDIR=str(root),
            LISTENBRAINZ_TOKEN="",
            LASTFM_API_KEY="",
            LASTFM_SHARED_SECRET="",
        )
        return env

    def _ipc_socket_path(self, state_dir, env):
        digest = hashlib.sha1(os.path.abspath(str(state_dir)).encode("utf-8")).hexdigest()[:8]
        runtime_dir = env.get("XDG_RUNTIME_DIR", "").strip() or tempfile.gettempdir()
        return Path(runtime_dir) / f"muzaiten-{digest}.sock"

    def _wait_for_ipc_socket(self, proc, socket_path, timeout=15):
        deadline = time.monotonic() + timeout
        last_err = ""
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                _, stderr = proc.communicate(timeout=5)
                self.fail(f"muzaiten exited early with code {proc.returncode}: {stderr}")
            try:
                with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as probe:
                    probe.settimeout(1.0)
                    probe.connect(str(socket_path))
                    return
            except OSError as exc:
                last_err = str(exc)
            time.sleep(0.05)
        self.fail(f"Timed out waiting for muzaiten IPC socket {socket_path}: {last_err}")

    def _wait_for_ipc_status(self, proc, ctl_env, state_dir, timeout=15):
        self._wait_for_ipc_socket(proc, self._ipc_socket_path(state_dir, ctl_env), timeout=timeout)
        status = subprocess.run(
            [str(CTL), "--json", "status"],
            env=ctl_env, capture_output=True, text=True, timeout=6,
        )
        self.assertEqual(status.returncode, 0, status.stderr)
        return json.loads(status.stdout)

    def _prepare_confirmed_isolated_bridge(self, tmp_path):
        root = tmp_path / "source"
        data = root / "data"
        state = root / "state"
        workspace = tmp_path / "workspace"
        root.mkdir(mode=0o700)
        state.mkdir(mode=0o700)
        workspace.mkdir(mode=0o700)
        legacy_fixture.seed(CONTRACT, data)
        (data / ".synthetic-legacy-bridge").unlink()
        (data / "observations.json").unlink()
        shutil.move(data / "state.sqlite", state / "state.sqlite")
        env = self._clean_env(tmp_path)
        env["MUZAITEN_STATE_ROOT"] = str(root)
        env["MUZAITEN_STORE_GENERATION"] = "legacy"
        base_cmd = [str(CTL), "--json", "legacy-bridge"]

        inspected = subprocess.run(base_cmd + ["inspect"], env=env, capture_output=True, text=True, timeout=30)
        self.assertEqual(inspected.returncode, 0, inspected.stderr)
        source_digest = json.loads(inspected.stdout)["source_digest"]

        prepared = subprocess.run(
            base_cmd + ["prepare", str(workspace), "bridge-storage-test", source_digest],
            env=env, capture_output=True, text=True, timeout=30,
        )
        self.assertEqual(prepared.returncode, 0, prepared.stderr)
        receipt = json.loads(prepared.stdout)
        generation = receipt["generation"]

        confirmed = subprocess.run(
            base_cmd + [
                "confirm", str(workspace), "bridge-storage-test",
                source_digest, receipt["preparation_digest"], "--prior", "legacy",
            ],
            env=env, capture_output=True, text=True, timeout=30,
        )
        self.assertEqual(confirmed.returncode, 0, confirmed.stderr)
        self.assertEqual(json.loads(confirmed.stdout)["selected"], generation)

        selected_env = dict(env, MUZAITEN_STORE_GENERATION="selected")
        runtime_config = data / "generations" / generation / "bridge-runtime/config"
        return root, generation, runtime_config, selected_env

    def test_dangling_dotted_state_alias_creates_private_state_dir(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            env = self._clean_env(root)

            # Case 1: relative alias state/missing/.. becomes valid when sibling data creates missing.
            case1 = root / "child-dotdot"
            case1.mkdir(mode=0o700)
            state_alias1 = case1 / "state-link"
            state_alias1.symlink_to("state/missing/..", target_is_directory=True)
            real_state1 = case1 / "state"
            data_dir1 = case1 / "state/missing/data"
            result = subprocess.run(
                [str(APP), "--check-storage", "--state-dir", str(state_alias1), "--data-dir", str(data_dir1)],
                env=env, capture_output=True, text=True, timeout=15, umask=0o002,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            report = json.loads(result.stdout.strip().splitlines()[-1])
            self.assertEqual(report["code"], "ready")
            self.assertTrue(os.path.samefile(state_alias1, real_state1))
            for created in (real_state1, data_dir1):
                mode = stat.S_IMODE(created.stat().st_mode)
                self.assertEqual(mode & 0o077, 0)
                self.assertEqual(mode & 0o700, 0o700)

            # Case 2: relative alias missing/../state resolves through missing/.. to state.
            case2 = root / "sibling-dotdot"
            case2.mkdir(mode=0o700)
            state_alias2 = case2 / "state-link"
            state_alias2.symlink_to("missing/../state", target_is_directory=True)
            real_state2 = case2 / "state"
            data_dir2 = real_state2 / "data"
            result = subprocess.run(
                [str(APP), "--check-storage", "--state-dir", str(state_alias2), "--data-dir", str(data_dir2)],
                env=env, capture_output=True, text=True, timeout=15, umask=0o002,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            report = json.loads(result.stdout.strip().splitlines()[-1])
            self.assertEqual(report["code"], "ready")
            self.assertTrue(os.path.samefile(state_alias2, real_state2))
            for created in (real_state2, data_dir2):
                mode = stat.S_IMODE(created.stat().st_mode)
                self.assertEqual(mode & 0o077, 0)
                self.assertEqual(mode & 0o700, 0o700)

            # Case 3: data path creates a missing parent and re-enters it through a second alias
            # with the configured state directory immediately below that parent.
            for absolute_second_alias in (False, True):
                for state_via_alias in (False, True):
                    label = f"{'abs' if absolute_second_alias else 'rel'}-{'alias' if state_via_alias else 'direct'}"
                    with self.subTest(reenter=label):
                        case3 = root / f"reenter-{label}"
                        case3.mkdir(mode=0o700)
                        real_parent = case3 / "parent"
                        second_alias = case3 / "parent-alias"
                        second_alias.symlink_to(
                            str(real_parent) if absolute_second_alias else "parent",
                            target_is_directory=True,
                        )
                        data_entry = case3 / "data-entry"
                        data_entry.symlink_to("parent/../parent-alias", target_is_directory=True)
                        real_state3 = real_parent / "state"
                        configured_state3 = (second_alias / "state") if state_via_alias else real_state3
                        configured_data3 = data_entry / "state/data"
                        real_data3 = real_state3 / "data"
                        result = subprocess.run(
                            [
                                str(APP), "--check-storage",
                                "--state-dir", str(configured_state3),
                                "--data-dir", str(configured_data3),
                            ],
                            env=env, capture_output=True, text=True, timeout=15, umask=0o002,
                        )
                        self.assertEqual(result.returncode, 0, result.stderr)
                        report = json.loads(result.stdout.strip().splitlines()[-1])
                        self.assertEqual(report["code"], "ready")
                        self.assertTrue(os.path.samefile(second_alias, real_parent))
                        self.assertTrue(os.path.samefile(configured_state3, real_state3))
                        for created in (real_state3, real_data3):
                            mode = stat.S_IMODE(created.stat().st_mode)
                            self.assertEqual(mode & 0o077, 0)
                            self.assertEqual(mode & 0o700, 0o700)

    def test_dangling_non_utf8_state_alias_creates_exact_private_target(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            env = self._clean_env(root)
            raw_root = os.fsencode(root)

            # Dangling leaf alias ending in raw non-UTF-8 byte 0xe9.
            leaf_alias_bytes = raw_root + b"/state-leaf-alias"
            raw_leaf_target = raw_root + b"/state-\xe9"
            mangled_leaf_target = raw_root + b"/state-\xef\xbf\xbd"
            os.symlink(b"state-\xe9", leaf_alias_bytes)
            result = subprocess.run(
                [str(APP), "--check-storage", "--state-dir", str(root / "state-leaf-alias")],
                env=env, capture_output=True, text=True, timeout=15, umask=0o002,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            report = json.loads(result.stdout.strip().splitlines()[-1])
            self.assertEqual(report["code"], "ready")
            target_stat = os.lstat(raw_leaf_target)
            self.assertTrue(stat.S_ISDIR(target_stat.st_mode))
            self.assertEqual(stat.S_IMODE(target_stat.st_mode) & 0o077, 0)
            self.assertEqual(stat.S_IMODE(target_stat.st_mode) & 0o700, 0o700)
            self.assertTrue(os.path.samefile(leaf_alias_bytes, raw_leaf_target))
            self.assertFalse(os.path.lexists(mangled_leaf_target))

            # Dangling nested alias with raw non-UTF-8 byte 0xe9 when dataDir runs before stateDir.
            nested_alias_bytes = raw_root + b"/state-nested-alias"
            raw_nested_state = raw_root + b"/missing-\xe9/state-\xe9"
            raw_nested_data = raw_nested_state + b"/data"
            mangled_nested_parent = raw_root + b"/missing-\xef\xbf\xbd"
            os.symlink(b"missing-\xe9/state-\xe9", nested_alias_bytes)
            result = subprocess.run(
                [
                    str(APP), "--check-storage",
                    "--state-dir", str(root / "state-nested-alias"),
                    "--data-dir", str(root / "state-nested-alias/data"),
                ],
                env=env, capture_output=True, text=True, timeout=15, umask=0o002,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            report = json.loads(result.stdout.strip().splitlines()[-1])
            self.assertEqual(report["code"], "ready")
            self.assertTrue(os.path.samefile(nested_alias_bytes, raw_nested_state))
            for raw_created in (raw_nested_state, raw_nested_data):
                created_stat = os.lstat(raw_created)
                self.assertTrue(stat.S_ISDIR(created_stat.st_mode))
                self.assertEqual(stat.S_IMODE(created_stat.st_mode) & 0o077, 0)
                self.assertEqual(stat.S_IMODE(created_stat.st_mode) & 0o700, 0o700)
            self.assertFalse(os.path.lexists(mangled_nested_parent))

    def test_fresh_desktop_startup_through_dangling_state_alias(self):
        self.assertTrue(CTL.is_file(), f"Missing muzaitenctl next to {APP}")
        for kind in ("parent", "leaf"):
            for absolute_target in (False, True):
                with self.subTest(kind=kind, absolute=absolute_target), tempfile.TemporaryDirectory() as tmp:
                    root = Path(tmp)
                    env = self._clean_env(root)
                    if kind == "parent":
                        missing_parent = root / "missing-parent"
                        alias = root / "state-parent-alias"
                        alias.symlink_to(
                            str(missing_parent) if absolute_target else "missing-parent",
                            target_is_directory=True,
                        )
                        state_arg = alias / "state"
                        real_state = missing_parent / "state"
                    else:
                        real_state = root / "missing-state"
                        alias = root / "state-leaf-alias"
                        alias.symlink_to(
                            str(real_state) if absolute_target else "missing-state",
                            target_is_directory=True,
                        )
                        state_arg = alias
                    real_data = real_state / "data"
                    socket_path = self._ipc_socket_path(state_arg, env)
                    self.assertFalse(real_state.exists())
                    self.assertFalse(state_arg.exists())

                    ctl_env = dict(env, MUZAITEN_STATE_DIR=str(state_arg), MUZAITEN_DATA_DIR=str(real_data))
                    with subprocess.Popen(
                        [str(APP), "--state-dir", str(state_arg), "--data-dir", str(real_data)],
                        env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, umask=0o002,
                    ) as app:
                        try:
                            # Wait directly on the desktop IPC socket without invoking muzaitenctl
                            # so the client cannot create the dangling state target on behalf of the app.
                            self._wait_for_ipc_socket(app, socket_path)
                            self.assertTrue(os.path.samefile(state_arg, real_state))
                            for created in (real_state, real_data):
                                mode = stat.S_IMODE(created.stat().st_mode)
                                self.assertEqual(mode & 0o077, 0)
                                self.assertEqual(mode & 0o700, 0o700)
                            status_proc = subprocess.run(
                                [str(CTL), "--json", "status"],
                                env=ctl_env, capture_output=True, text=True, timeout=6,
                            )
                            self.assertEqual(status_proc.returncode, 0, status_proc.stderr)
                            status = json.loads(status_proc.stdout)
                            self.assertIsInstance(status, dict)
                        finally:
                            if app.poll() is None:
                                app.terminate()
                            try:
                                app.communicate(timeout=10)
                            except subprocess.TimeoutExpired:
                                app.kill()
                                app.communicate()

                    self.assertTrue(os.path.samefile(state_arg, real_state))
                    for created in (real_state, real_data):
                        mode = stat.S_IMODE(created.stat().st_mode)
                        self.assertEqual(mode & 0o077, 0)
                        self.assertEqual(mode & 0o700, 0o700)

    def test_confirmed_bridge_runtime_config_preserves_explicit_cache_bind_mount(self):
        if os.geteuid() == 0:
            self.skipTest("root bypasses permissions")
        if shutil.which("bwrap") is None:
            self.skipTest("bwrap is required for bind-mount verification")
        self.assertTrue(CTL.is_file(), f"Missing muzaitenctl next to {APP}")
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            root, generation, runtime_config, selected_env = self._prepare_confirmed_isolated_bridge(tmp_path)
            shared_phys = tmp_path / "shared-explicit-cache"
            shared_phys.mkdir(mode=0o755)
            shared_phys.chmod(0o2755)
            explicit_cache = root / "explicit-cache"
            explicit_cache.mkdir(mode=0o700)
            runtime_config.mkdir(parents=True, mode=0o700, exist_ok=True)
            self.assertEqual(stat.S_IMODE(shared_phys.stat().st_mode), 0o2755)

            bwrap_prefix = [
                "bwrap", "--die-with-parent", "--ro-bind", "/", "/", "--dev", "/dev", "--proc", "/proc",
                "--bind", str(tmp_path), str(tmp_path),
                "--bind", str(shared_phys), str(explicit_cache),
                "--bind", str(shared_phys), str(runtime_config),
                "--",
            ]

            check = subprocess.run(
                bwrap_prefix + [str(APP), "--check-storage", "--state-root", str(root), "--cache-dir", str(explicit_cache)],
                env=selected_env, capture_output=True, text=True, timeout=20,
            )
            self.assertEqual(check.returncode, 0, check.stderr)
            report = json.loads(check.stdout.strip().splitlines()[-1])
            self.assertEqual(report["code"], "ready", report)
            self.assertEqual(stat.S_IMODE(shared_phys.stat().st_mode), 0o2755)

            with subprocess.Popen(
                bwrap_prefix + [str(APP), "--state-root", str(root), "--cache-dir", str(explicit_cache)],
                env=selected_env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True,
            ) as app:
                try:
                    status = self._wait_for_ipc_status(app, selected_env, root / "state")
                    self.assertEqual(status.get("generation"), generation)
                finally:
                    if app.poll() is None:
                        app.terminate()
                    try:
                        app.communicate(timeout=10)
                    except subprocess.TimeoutExpired:
                        app.kill()
                        app.communicate()

            self.assertEqual(stat.S_IMODE(shared_phys.stat().st_mode), 0o2755)

    def test_confirmed_bridge_config_health_reconciles_physical_inode(self):
        if os.geteuid() == 0:
            self.skipTest("root bypasses permissions")
        if shutil.which("bwrap") is None:
            self.skipTest("bwrap is required for bind-mount verification")
        self.assertTrue(CTL.is_file(), f"Missing muzaitenctl next to {APP}")
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            root, _, runtime_config, selected_env = self._prepare_confirmed_isolated_bridge(tmp_path)
            home_config = root / "config"
            home_config.mkdir(mode=0o700, exist_ok=True)
            runtime_config.mkdir(parents=True, mode=0o700, exist_ok=True)

            shared_phys = tmp_path / "shared-config-phys"
            shared_phys.mkdir(mode=0o755)
            shared_phys.chmod(0o755)

            # Case 1: two read-only bind views to one physical 0755 directory report one optional config issue.
            two_ro = subprocess.run(
                [
                    "bwrap", "--die-with-parent", "--ro-bind", "/", "/", "--dev", "/dev", "--proc", "/proc",
                    "--bind", str(tmp_path), str(tmp_path),
                    "--ro-bind", str(shared_phys), str(home_config),
                    "--ro-bind", str(shared_phys), str(runtime_config),
                    "--", str(APP), "--check-storage", "--state-root", str(root),
                ],
                env=selected_env, capture_output=True, text=True, timeout=20,
            )
            self.assertEqual(two_ro.returncode, 0, two_ro.stderr)
            two_ro_report = json.loads(two_ro.stdout.strip().splitlines()[-1])
            self.assertTrue(two_ro_report["ok"])
            self.assertEqual(two_ro_report["code"], "degraded")
            self.assertEqual(len(two_ro_report["issues"]), 1, two_ro_report)
            self.assertEqual(two_ro_report["issues"][0]["store"], "config")
            self.assertFalse(two_ro_report["issues"][0]["required"])
            self.assertEqual(stat.S_IMODE(shared_phys.stat().st_mode), 0o755)

            # Case 2: home read-only + runtime writable bind view to the same 0755 directory
            # repairs to 0700 and reports ready immediately on the first invocation.
            mixed = subprocess.run(
                [
                    "bwrap", "--die-with-parent", "--ro-bind", "/", "/", "--dev", "/dev", "--proc", "/proc",
                    "--bind", str(tmp_path), str(tmp_path),
                    "--ro-bind", str(shared_phys), str(home_config),
                    "--bind", str(shared_phys), str(runtime_config),
                    "--", str(APP), "--check-storage", "--state-root", str(root),
                ],
                env=selected_env, capture_output=True, text=True, timeout=20,
            )
            self.assertEqual(mixed.returncode, 0, mixed.stderr)
            mixed_report = json.loads(mixed.stdout.strip().splitlines()[-1])
            self.assertTrue(mixed_report["ok"])
            self.assertEqual(mixed_report["code"], "ready", mixed_report)
            self.assertEqual(mixed_report["issues"], [])
            self.assertEqual(stat.S_IMODE(shared_phys.stat().st_mode), 0o700)

            # Case 3: two distinct physical 0755 directories both read-only report two separate config issues.
            phys_home = tmp_path / "distinct-home-config"
            phys_runtime = tmp_path / "distinct-runtime-config"
            phys_home.mkdir(mode=0o755)
            phys_home.chmod(0o755)
            phys_runtime.mkdir(mode=0o755)
            phys_runtime.chmod(0o755)
            distinct_ro = subprocess.run(
                [
                    "bwrap", "--die-with-parent", "--ro-bind", "/", "/", "--dev", "/dev", "--proc", "/proc",
                    "--bind", str(tmp_path), str(tmp_path),
                    "--ro-bind", str(phys_home), str(home_config),
                    "--ro-bind", str(phys_runtime), str(runtime_config),
                    "--", str(APP), "--check-storage", "--state-root", str(root),
                ],
                env=selected_env, capture_output=True, text=True, timeout=20,
            )
            self.assertEqual(distinct_ro.returncode, 0, distinct_ro.stderr)
            distinct_report = json.loads(distinct_ro.stdout.strip().splitlines()[-1])
            self.assertTrue(distinct_report["ok"])
            self.assertEqual(distinct_report["code"], "degraded")
            self.assertEqual(len(distinct_report["issues"]), 2, distinct_report)
            self.assertTrue(all(i["store"] == "config" and not i["required"] for i in distinct_report["issues"]))
            self.assertEqual({i["path"] for i in distinct_report["issues"]}, {str(home_config), str(runtime_config)})
            self.assertEqual(stat.S_IMODE(phys_home.stat().st_mode), 0o755)
            self.assertEqual(stat.S_IMODE(phys_runtime.stat().st_mode), 0o755)

    def test_sigterm_graceful_shutdown_removes_lock_and_allows_immediate_restart(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            env = self._clean_env(root)
            env["MUZAITEN_STATE_ROOT"] = str(root)
            state_dir = root / "state"
            socket_path = self._ipc_socket_path(state_dir, env)
            lock_path = state_dir / "muzaiten.lock"

            for attempt in range(2):
                with self.subTest(attempt=attempt):
                    with subprocess.Popen(
                        [str(APP), "--state-root", str(root)],
                        env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True,
                    ) as app:
                        try:
                            self._wait_for_ipc_socket(app, socket_path)
                            self.assertTrue(lock_path.exists())
                            app.send_signal(signal.SIGTERM)
                            _, stderr = app.communicate(timeout=10)
                            self.assertEqual(app.returncode, 0, stderr)
                        finally:
                            if app.poll() is None:
                                app.kill()
                                app.communicate()
                    self.assertFalse(lock_path.exists())

    def test_selected_core_preflight_rejects_damaged_tracks_schema(self):
        self.assertTrue(CTL.is_file(), f"Missing muzaitenctl next to {APP}")
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            root, generation, _, selected_env = self._prepare_confirmed_isolated_bridge(tmp_path)
            bridge_library = root / "data/generations" / generation / "bridge-runtime/data/library.sqlite"
            self.assertTrue(bridge_library.is_file(), f"Missing bridge runtime library at {bridge_library}")

            # Build an unbridged named Core/History pair alongside its runtime library.sqlite.
            unbridged = tmp_path / "unbridged"
            unbridged_gen = unbridged / "data/generations" / generation
            unbridged_gen.mkdir(parents=True, mode=0o700)
            source_gen = root / "data/generations" / generation
            for name in ("core.sqlite", "history.sqlite", "core.sqlite.accepted", "history.sqlite.accepted"):
                src = source_gen / name
                if src.is_file():
                    shutil.copy2(src, unbridged_gen / name)
            unbridged_library = unbridged / "data/library.sqlite"
            shutil.copy2(bridge_library, unbridged_library)
            unbridged_xdg = tmp_path / "unbridged-xdg"
            unbridged_xdg.mkdir(mode=0o700)
            unbridged_env = self._clean_env(unbridged_xdg)
            unbridged_env["MUZAITEN_STATE_ROOT"] = str(unbridged)
            unbridged_env["MUZAITEN_STORE_GENERATION"] = generation

            cases = [
                ("confirmed-bridge", root, bridge_library, selected_env),
                ("unbridged-pair", unbridged, unbridged_library, unbridged_env),
            ]
            for label, state_root, library_path, env in cases:
                with self.subTest(case=label):
                    healthy = subprocess.run(
                        [str(APP), "--check-storage", "--state-root", str(state_root)],
                        env=env, capture_output=True, text=True, timeout=20,
                    )
                    self.assertEqual(healthy.returncode, 0, healthy.stderr)
                    healthy_report = json.loads(healthy.stdout.strip().splitlines()[-1])
                    self.assertEqual(healthy_report["code"], "ready", healthy_report)
                    self.assertEqual(healthy_report["issues"], [])

                    db = sqlite3.connect(library_path)
                    try:
                        with db:
                            triggers = db.execute(
                                "SELECT name FROM sqlite_master WHERE type='trigger' AND tbl_name='tracks'"
                            ).fetchall()
                            for (trigger_name,) in triggers:
                                db.execute(f'DROP TRIGGER "{trigger_name}"')
                            db.execute("ALTER TABLE tracks DROP COLUMN bit_depth")
                    finally:
                        db.close()
                    missing_col = subprocess.run(
                        [str(APP), "--check-storage", "--state-root", str(state_root)],
                        env=env, capture_output=True, text=True, timeout=20,
                    )
                    self.assertEqual(missing_col.returncode, 2, missing_col.stdout + missing_col.stderr)
                    col_report = json.loads(missing_col.stdout.strip().splitlines()[-1])
                    self.assertFalse(col_report["ok"])
                    self.assertEqual(col_report["code"], "storage_unavailable", col_report)
                    self.assertTrue(
                        any(i["store"] == "library" and i["required"] for i in col_report["issues"]),
                        col_report,
                    )

                    db = sqlite3.connect(library_path)
                    try:
                        with db:
                            db.execute("DROP TABLE tracks")
                    finally:
                        db.close()
                    missing_table = subprocess.run(
                        [str(APP), "--check-storage", "--state-root", str(state_root)],
                        env=env, capture_output=True, text=True, timeout=20,
                    )
                    self.assertEqual(missing_table.returncode, 2, missing_table.stdout + missing_table.stderr)
                    table_report = json.loads(missing_table.stdout.strip().splitlines()[-1])
                    self.assertFalse(table_report["ok"])
                    self.assertEqual(table_report["code"], "storage_unavailable", table_report)
                    self.assertTrue(
                        any(
                            i["store"] == "library" and i["required"] and "tracks" in i["error"]
                            for i in table_report["issues"]
                        ),
                        table_report,
                    )


if __name__ == "__main__":
    unittest.main()

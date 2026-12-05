"""Profile selection at the app, offline CLI and indexer entry points."""
import ctypes
import hashlib
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import time
import unittest

APP, CTL, FEATURES = (Path(name).resolve() for name in sys.argv[1:4])
del sys.argv[1:4]

IN_OPEN = 0x20
inotify = ctypes.CDLL(None, use_errno=True)


def tree(root):
    return {str(p.relative_to(root)): (
        os.readlink(p) if p.is_symlink() else
        (p.stat().st_mtime_ns, hashlib.sha256(p.read_bytes()).hexdigest()) if p.is_file() else p.stat().st_mode
    ) for p in root.rglob("*")}


class StoreGenerationTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="generation-")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.selected = self.root / "selected"
        self.sibling = self.root / "sibling"
        self.sibling.mkdir()
        runtime = self.root / "runtime"
        runtime.mkdir(mode=0o700)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("MUZAITEN_")}
        for kind in ("DATA", "STATE", "CACHE", "CONFIG"):
            self.env[f"XDG_{kind}_HOME"] = str(self.root / f"xdg-{kind.lower()}")
        self.env.update(QT_QPA_PLATFORM="offscreen", MUZAITEN_DEMO_SILENT_AUDIO="1",
                        MUZAITEN_STATE_ROOT=str(self.selected), LISTENBRAINZ_TOKEN="",
                        LASTFM_API_KEY="", LASTFM_SHARED_SECRET="", XDG_DATA_DIRS=str(self.root / "system-data"),
                        XDG_RUNTIME_DIR=str(runtime), PATH="/usr/bin:/bin", UV_TOOL_BIN_DIR=str(self.root / "uv-bin"))

    def invoke(self, binary, *args, **env):
        return subprocess.run([str(binary), *(["features"] if binary is FEATURES else []), *map(str, args)], cwd=self.root,
                              env=self.env | env, capture_output=True, text=True, timeout=30)

    def launch(self, root, **env):
        result = self.invoke(APP, "--state-root", root, "--demo-screens", self.root / "images",
                             "--demo-theme", "light", "--demo-file-explorer-system-path", self.root, **env)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((root / "state/state.sqlite").is_file())
        self.assertTrue((root / "config/muzaiten.conf").is_file())

    def refusal(self, binary, *args, message, **env):
        before = tree(self.root)
        watcher = inotify.inotify_init1(os.O_NONBLOCK | os.O_CLOEXEC)
        self.assertGreaterEqual(watcher, 0, os.strerror(ctypes.get_errno()))
        try:
            for file in self.root.rglob("*.sqlite"):
                if not file.is_file():
                    continue
                watch = inotify.inotify_add_watch(watcher, os.fsencode(file), IN_OPEN)
                self.assertGreaterEqual(watch, 0, os.strerror(ctypes.get_errno()))
            result = self.invoke(binary, *args, MUZAITEN_STORE_GENERATION="domain-test", **env)
            with self.assertRaises(BlockingIOError, msg=f"{binary.name} opened a database before refusing"):
                os.read(watcher, 4096)
        finally:
            os.close(watcher)
        self.assertNotEqual(result.returncode, 0, result)
        self.assertIn(message, result.stderr + result.stdout)
        if binary == APP:
            report = next(json.loads(line) for line in (result.stderr + result.stdout).splitlines()
                          if line.startswith("{"))
            self.assertEqual(report["phase"], "selection")
        self.assertEqual(tree(self.root), before)

    def test_explicit_containment_and_parser_order(self):
        for binary, args in [(APP, ("--check-storage",)), (CTL, ("search", "isolated")),
                             (CTL, ("semantic-search", "--query-vector-json", "[1,0]", "fixture")),
                             (FEATURES, ("query", "fixture")), (FEATURES, ("status", "--semantic-only"))]:
            with self.subTest(binary=binary.name):
                self.refusal(binary, *args, message="'domain-test' is unavailable")
                self.refusal(binary, *args, message="requires an explicit isolated state root", MUZAITEN_STATE_ROOT="")
                help_result = self.invoke(binary, "--help", MUZAITEN_STORE_GENERATION="domain-test")
                self.assertEqual(help_result.returncode, 0, help_result.stderr)
        self.refusal(APP, "--check-storage", "--state-root", self.selected,
                     "--data-dir", self.selected / "storage", message="'domain-test' is unavailable",
                     MUZAITEN_STATE_ROOT=str(self.sibling), MUZAITEN_DATA_DIR=str(self.sibling / "data"))
        self.refusal(APP, "--dev-state", "--check-storage", message="'domain-test' is unavailable",
                     MUZAITEN_STATE_ROOT="")
        self.refusal(CTL, "search", "isolated", message="'domain-test' is unavailable",
                     MUZAITEN_STATE_ROOT="", MUZAITEN_DEV_STATE="1")
        malformed = self.invoke(FEATURES, "refresh", "--library", MUZAITEN_STORE_GENERATION="domain-test")
        self.assertIn("refresh --library needs a path", malformed.stderr)

    def test_mixed_profiles_refuse_before_opening_or_bootstrap(self):
        data = self.sibling / "data"
        data.mkdir()
        with sqlite3.connect(data / "library.sqlite") as db:
            db.execute("CREATE TABLE preserved(value TEXT)")
        self.refusal(APP, "--state-root", self.selected, "--data-dir", self.sibling / "data",
                     "--check-storage", message="escapes the isolated state root")
        self.refusal(CTL, "search", "isolated", message="escapes the isolated state root",
                     MUZAITEN_DATA_DIR=str(self.sibling / "data"))
        self.refusal(CTL, "genre-alias", "set", "isolated-old", "isolated-new",
                     message="escapes the isolated state root", MUZAITEN_DATA_DIR=str(self.sibling / "data"))
        self.refusal(FEATURES, "refresh", "--library", self.sibling / "data/library.sqlite",
                     message="escapes the isolated state root")
        self.refusal(APP, "--state-root", self.root / "xdg-data/muzaiten", "--check-storage",
                     message="overlaps the ordinary profile")

    def test_symlinked_directory_file_and_missing_suffix(self):
        self.launch(self.sibling)
        self.selected.mkdir()
        link = self.selected / "data"
        link.symlink_to(self.sibling / "data", target_is_directory=True)
        self.refusal(APP, "--demo-screens", self.root / "refused-images",
                     message="escapes the isolated state root")
        self.refusal(CTL, "unpin-copy", "7", message="escapes the isolated state root",
                     MUZAITEN_DATA_DIR=str(link / "not-created"))
        link.unlink()
        link.mkdir()
        (link / "library.sqlite").symlink_to(self.sibling / "data/library.sqlite")
        self.refusal(CTL, "unpin-copy", "7", message="escapes the isolated state root")
        self.refusal(APP, "--check-storage", message="escapes the isolated state root")
        (link / "library.sqlite").unlink()
        (link / "library.sqlite").symlink_to(self.selected / "missing")
        self.refusal(CTL, "search", "isolated", message="Cannot verify an isolated store path")

    def test_missing_dotdot_cannot_bypass_containment_or_overlap(self):
        self.selected.mkdir()
        iso_link = self.root / "iso_link"
        iso_link.symlink_to(self.selected, target_is_directory=True)
        for kind in ("DATA", "STATE", "CACHE", "CONFIG"):
            with self.subTest(xdg=f"XDG_{kind}_HOME"):
                self.refusal(
                    APP, "--check-storage",
                    message="Cannot verify an isolated store path",
                    **{f"XDG_{kind}_HOME": str(self.root / "missing/../iso_link")},
                )

        outside = self.root / "outside"
        outside.mkdir()
        escape = self.selected / "escape"
        escape.symlink_to(outside, target_is_directory=True)
        self.refusal(
            FEATURES, "refresh", "--features", self.selected / "missing/../escape/sub/features.sqlite",
            message="Cannot verify an isolated store path",
        )
        self.assertFalse((outside / "sub").exists())

        dangling = self.selected / "dangling"
        dangling.symlink_to(self.selected / "missing/../escape", target_is_directory=True)
        self.refusal(
            FEATURES, "refresh", "--features", dangling / "sub/features.sqlite",
            message="Cannot verify an isolated store path",
        )
        self.assertFalse((outside / "sub").exists())
        dangling.unlink()

        # Existing symlink followed by ".." still follows POSIX resolution.
        sub = self.selected / "sub"
        sub.mkdir()
        existing_link = self.selected / "existing_link"
        existing_link.symlink_to(sub, target_is_directory=True)
        self.refusal(
            FEATURES, "refresh", "--features", existing_link / "../data/features.sqlite",
            message="'domain-test' is unavailable",
        )
        self.refusal(
            FEATURES, "refresh", "--features", existing_link / "../escape/sub/features.sqlite",
            message="escapes the isolated state root",
        )
        out_nested = outside / "nested"
        out_nested.mkdir()
        out_link = self.selected / "out_link"
        out_link.symlink_to(out_nested, target_is_directory=True)
        self.refusal(
            FEATURES, "refresh", "--features", out_link / "../sub/features.sqlite",
            message="escapes the isolated state root",
        )

        xdg_overlap_sub = self.root / "xdg-overlap/sub"
        xdg_overlap_sub.mkdir(parents=True)
        (self.root / "xdg-overlap/muzaiten").symlink_to(self.selected, target_is_directory=True)
        xdg_overlap_link = self.root / "xdg-overlap-link"
        xdg_overlap_link.symlink_to(xdg_overlap_sub, target_is_directory=True)
        self.refusal(
            APP, "--check-storage",
            message="overlaps the ordinary profile",
            XDG_DATA_HOME=str(xdg_overlap_link / ".."),
        )

        xdg_ok_sub = self.root / "xdg-ok/sub"
        xdg_ok_sub.mkdir(parents=True)
        xdg_ok_link = self.root / "xdg-ok-link"
        xdg_ok_link.symlink_to(xdg_ok_sub, target_is_directory=True)
        self.refusal(
            APP, "--check-storage",
            message="'domain-test' is unavailable",
            XDG_DATA_HOME=str(xdg_ok_link / ".."),
        )

    def test_contained_symlink_and_escaped_sidecar(self):
        self.launch(self.selected)
        alias = self.selected / "alias"
        alias.symlink_to(self.selected / "data", target_is_directory=True)
        self.refusal(CTL, "unpin-copy", "7", message="'domain-test' is unavailable",
                     MUZAITEN_DATA_DIR=str(alias))
        (self.sibling / "sidecar").touch()
        (self.selected / "data/library.sqlite-wal").symlink_to(self.sibling / "sidecar")
        self.refusal(CTL, "search", "isolated", message="escapes the isolated state root")

    def test_legacy_app_search_and_offline_writes(self):
        self.launch(self.sibling)
        sibling_before = tree(self.sibling)
        self.launch(self.selected, MUZAITEN_STORE_GENERATION="legacy")
        library = self.selected / "data/library.sqlite"
        features = self.selected / "data/features.sqlite"
        song = self.root / "selected-song.wav"
        with sqlite3.connect(features) as db:
            db.executescript("CREATE TABLE meta (key TEXT, value TEXT);"
                             "INSERT INTO meta VALUES ('schema_version', '5');"
                             "CREATE TABLE files (path TEXT, status TEXT, content_group_id INTEGER);")
            db.execute("INSERT INTO files VALUES (?, 'ok', 7)", (str(song),))
        result = self.invoke(CTL, "search", "--cache-info")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((self.selected / "cache/search-index.cache").is_file())
        result = self.invoke(CTL, "pin-copy", 7, song)
        self.assertEqual(result.returncode, 0, result.stderr)
        with sqlite3.connect(library) as db:
            self.assertEqual(db.execute("SELECT pinned_path FROM content_group_pins").fetchone(), (str(song),))
        self.refusal(CTL, "unpin-copy", 7, message="'domain-test' is unavailable")
        result = self.invoke(CTL, "unpin-copy", "7")
        self.assertEqual(result.returncode, 0, result.stderr)
        with sqlite3.connect(library) as db:
            self.assertEqual(db.execute("SELECT count(*) FROM content_group_pins").fetchone(), (0,))
        self.assertEqual(tree(self.sibling), sibling_before)

    def test_normal_bootstrap_and_ipc_use_selected_state(self):
        self.launch(self.sibling)
        before = tree(self.sibling)
        with subprocess.Popen([str(APP), "--state-root", str(self.selected)], cwd=self.root,
                              env=self.env | {"MUZAITEN_STATE_ROOT": str(self.sibling)},
                              stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True) as app:
            try:
                deadline = time.monotonic() + 15
                while True:
                    status = self.invoke(CTL, "status", "--json")
                    if status.returncode == 0:
                        break
                    if app.poll() is not None or time.monotonic() >= deadline:
                        self.fail(status.stderr)
                    time.sleep(0.05)
                self.assertIsInstance(json.loads(status.stdout), dict)
                self.assertTrue((self.selected / "state/state.sqlite").is_file())
            finally:
                app.terminate()
                try:
                    app.communicate(timeout=5)
                except subprocess.TimeoutExpired:
                    app.kill()
                    app.communicate()
        self.assertEqual(tree(self.sibling), before)

    def test_legacy_diagnostics_leave_a_fresh_root_without_stores(self):
        result = self.invoke(FEATURES, "status", "--semantic-only", "--json")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(self.selected.exists())
        result = self.invoke(APP, "--check-storage")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)["phase"], "preflight")
        self.assertFalse(list(self.selected.rglob("*.sqlite")))
        self.assertFalse((self.selected / "config/muzaiten.conf").exists())

    def test_legacy_config_and_category_precedence(self):
        config = self.root / "xdg-config/muzaiten"
        config.mkdir(parents=True)
        data = self.sibling / "data"
        data.mkdir()
        broken = data / "library.sqlite"
        broken.write_bytes(b"fixture is not SQLite")
        (config / "muzaiten.conf").write_text(f"[paths]\ndata={data}\n")

        result = self.invoke(APP, "--check-storage", MUZAITEN_STATE_ROOT="")
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertEqual(json.loads(result.stdout)["issues"][0]["path"], str(broken))
        self.assertTrue((self.root / "xdg-state/muzaiten").is_dir())

        override = str(self.selected / "data")
        result = self.invoke(APP, "--check-storage", MUZAITEN_STATE_ROOT="", MUZAITEN_DATA_DIR=override)
        self.assertEqual(result.returncode, 0, result.stdout)
        result = self.invoke(APP, "--check-storage", "--data-dir", data,
                             MUZAITEN_STATE_ROOT="", MUZAITEN_DATA_DIR=override)
        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertEqual(json.loads(result.stdout)["issues"][0]["path"], str(broken))
        result = self.invoke(APP, "--check-storage")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(broken.read_bytes(), b"fixture is not SQLite")

    def test_selected_generation_pointer_and_default_legacy(self):
        # Missing pointer fails cleanly before opening any database.
        missing = self.invoke(CTL, "search", "--cache-info", MUZAITEN_STORE_GENERATION="selected")
        self.assertNotEqual(missing.returncode, 0)
        self.assertIn("No selected store generation", missing.stderr)

        # Symlinked pointer escaping the isolated root is refused without opening databases.
        gens = self.selected / "data/generations"
        gens.mkdir(parents=True, mode=0o700)
        outside = self.sibling / "outside-selected.cbor"
        outside.write_bytes(b"not-cbor")
        (gens / "selected.cbor").symlink_to(outside)
        escaped = self.invoke(CTL, "search", "--cache-info", MUZAITEN_STORE_GENERATION="selected")
        self.assertNotEqual(escaped.returncode, 0)
        self.assertIn("escapes the isolated state root", escaped.stderr)
        (gens / "selected.cbor").unlink()

        # Non-canonical or corrupt pointer is refused.
        bad_fd = os.open(gens / "selected.cbor", os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        os.write(bad_fd, b"corrupt")
        os.close(bad_fd)
        bad = self.invoke(CTL, "search", "--cache-info", MUZAITEN_STORE_GENERATION="selected")
        self.assertNotEqual(bad.returncode, 0)
        (gens / "selected.cbor").unlink()

        # Default (unset) and explicit legacy keep selecting legacy stores even when selected.cbor exists.
        self.launch(self.selected, MUZAITEN_STORE_GENERATION="legacy")
        for value in (None, "legacy"):
            env = {} if value is None else {"MUZAITEN_STORE_GENERATION": value}
            result = self.invoke(CTL, "search", "--cache-info", **env)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertTrue((self.selected / "cache/search-index.cache").is_file())

    def test_unpublished_fresh_restore_stage_refuses_legacy_and_unset_selection(self):
        def encode_cbor_head(major, value):
            prefix = major << 5
            if value < 24:
                return bytes([prefix | value])
            if value < 256:
                return bytes([prefix | 24, value])
            if value < 65536:
                return bytes([prefix | 25]) + value.to_bytes(2, "big")
            if value < (1 << 32):
                return bytes([prefix | 26]) + value.to_bytes(4, "big")
            return bytes([prefix | 27]) + value.to_bytes(8, "big")

        def encode_cbor_value(value):
            if isinstance(value, bool):
                return b"\xf5" if value else b"\xf4"
            if isinstance(value, int):
                return encode_cbor_head(0, value)
            if isinstance(value, str):
                raw = value.encode("utf-8")
                return encode_cbor_head(3, len(raw)) + raw
            if isinstance(value, dict):
                entries = [(encode_cbor_value(k), encode_cbor_value(v)) for k, v in value.items()]
                entries.sort(key=lambda item: item[0])
                return encode_cbor_head(5, len(entries)) + b"".join(k + v for k, v in entries)
            raise TypeError(type(value))

        # Construct a canonical UUIDv7 localgen ID and matching fresh-profile stage owner.
        alphabet = "0123456789abcdefghjkmnpqrstvwxyz"
        raw = bytearray(16)
        raw[0:6] = (1_700_000_000_001).to_bytes(6, "big")
        raw[6] = 0x70
        raw[7] = 0x01
        raw[8] = 0x80
        raw[15] = 0x01
        pending, bits, chars = 0, 2, []
        for byte in raw:
            pending = (pending << 8) | byte
            bits += 8
            while bits >= 5:
                bits -= 5
                chars.append(alphabet[(pending >> bits) & 31])
        gen_id = f"localgen_{''.join(chars)}"

        stage_parent = self.root / "fresh-stage-parent"
        stage_parent.mkdir(mode=0o700)
        stage_dir = stage_parent / f".muzaiten-restore-{gen_id}"
        stage_dir.mkdir(mode=0o700)
        (stage_dir / "data/generations" / gen_id).mkdir(parents=True, mode=0o700)
        stage_stat = os.lstat(stage_dir)
        owner = stage_parent / ".muzaiten-restore.owner"
        owner.write_bytes(encode_cbor_value({
            "version": 1,
            "kind": "fresh-profile",
            "stage": stage_dir.name,
            "dev": stage_stat.st_dev,
            "ino": stage_stat.st_ino,
            "target": "published-profile",
            "generation": gen_id,
            "operation": "op-stage-fence",
        }))
        owner.chmod(0o600)

        before = tree(stage_parent)
        for label, sel_env in (
            ("unset", {"MUZAITEN_STATE_ROOT": str(stage_dir)}),
            ("legacy", {"MUZAITEN_STATE_ROOT": str(stage_dir), "MUZAITEN_STORE_GENERATION": "legacy"}),
            ("selected", {"MUZAITEN_STATE_ROOT": str(stage_dir), "MUZAITEN_STORE_GENERATION": "selected"}),
            ("explicit", {"MUZAITEN_STATE_ROOT": str(stage_dir), "MUZAITEN_STORE_GENERATION": gen_id}),
        ):
            with self.subTest(selector=label):
                check = self.invoke(APP, "--check-storage", **sel_env)
                self.assertEqual(check.returncode, 2, check)
                self.assertIn("unpublished fresh restore stage", check.stdout + check.stderr)
                demo = self.invoke(APP, "--demo-screens", self.root / "blocked-images", **sel_env)
                self.assertEqual(demo.returncode, 2, demo)
                self.assertIn("unpublished fresh restore stage", demo.stdout + demo.stderr)
                ctl_res = self.invoke(CTL, "search", "--cache-info", **sel_env)
                self.assertNotEqual(ctl_res.returncode, 0, ctl_res)
                self.assertIn("unpublished fresh restore stage", ctl_res.stdout + ctl_res.stderr)
                feat_res = self.invoke(FEATURES, "status", "--semantic-only", **sel_env)
                self.assertNotEqual(feat_res.returncode, 0, feat_res)
                self.assertIn("unpublished fresh restore stage", feat_res.stdout + feat_res.stderr)
        self.assertEqual(tree(stage_parent), before)
        for forbidden in ("data/library.sqlite", "data/history.sqlite", "data/playlists.sqlite", "state/state.sqlite"):
            self.assertFalse((stage_dir / forbidden).exists())

        # Category and runtime directory overrides pointing directly to the stage root or any
        # nested directory inside it must also refuse before creating or opening any file.
        nested_dir = stage_dir / "data/generations" / gen_id
        for label, extra_args, override_env in (
            ("data-dir-stage-legacy", (), {
                "MUZAITEN_STATE_ROOT": "",
                "MUZAITEN_STORE_GENERATION": "legacy",
                "MUZAITEN_DATA_DIR": str(stage_dir),
            }),
            ("data-dir-stage-unset", (), {
                "MUZAITEN_STATE_ROOT": "",
                "MUZAITEN_DATA_DIR": str(stage_dir),
            }),
            ("data-dir-nested-legacy", (), {
                "MUZAITEN_STATE_ROOT": "",
                "MUZAITEN_STORE_GENERATION": "legacy",
                "MUZAITEN_DATA_DIR": str(nested_dir),
            }),
            ("state-dir-stage", (), {
                "MUZAITEN_STATE_ROOT": "",
                "MUZAITEN_STORE_GENERATION": "legacy",
                "MUZAITEN_STATE_DIR": str(stage_dir),
            }),
            ("cache-dir-stage", (), {
                "MUZAITEN_STATE_ROOT": "",
                "MUZAITEN_STORE_GENERATION": "legacy",
                "MUZAITEN_CACHE_DIR": str(stage_dir),
            }),
            ("config-dir-stage", (), {
                "MUZAITEN_STATE_ROOT": "",
                "MUZAITEN_STORE_GENERATION": "legacy",
                "MUZAITEN_CONFIG_DIR": str(stage_dir),
            }),
            ("runtime-dir-stage", (), {
                "MUZAITEN_STATE_ROOT": "",
                "MUZAITEN_STORE_GENERATION": "legacy",
                "XDG_RUNTIME_DIR": str(stage_dir),
            }),
            ("cli-data-dir-stage", ("--data-dir", stage_dir), {
                "MUZAITEN_STATE_ROOT": "",
                "MUZAITEN_STORE_GENERATION": "legacy",
            }),
        ):
            with self.subTest(override=label):
                check = self.invoke(APP, "--check-storage", *extra_args, **override_env)
                self.assertEqual(check.returncode, 2, check)
                self.assertIn("unpublished fresh restore stage", check.stdout + check.stderr)
                demo = self.invoke(APP, "--demo-screens", self.root / f"blocked-{label}", *extra_args, **override_env)
                self.assertEqual(demo.returncode, 2, demo)
                self.assertIn("unpublished fresh restore stage", demo.stdout + demo.stderr)
                if not extra_args:
                    ctl_res = self.invoke(CTL, "search", "--cache-info", **override_env)
                    self.assertNotEqual(ctl_res.returncode, 0, ctl_res)
                    self.assertIn("unpublished fresh restore stage", ctl_res.stdout + ctl_res.stderr)
                    feat_res = self.invoke(FEATURES, "status", "--semantic-only", **override_env)
                    self.assertNotEqual(feat_res.returncode, 0, feat_res)
                    self.assertIn("unpublished fresh restore stage", feat_res.stdout + feat_res.stderr)
        explicit_feat = self.invoke(FEATURES, "refresh", "--library", stage_dir / "library.sqlite",
                                    MUZAITEN_STATE_ROOT="", MUZAITEN_STORE_GENERATION="legacy")
        self.assertNotEqual(explicit_feat.returncode, 0, explicit_feat)
        self.assertIn("unpublished fresh restore stage", explicit_feat.stdout + explicit_feat.stderr)
        self.assertEqual(tree(stage_parent), before)
        self.assertFalse((stage_dir / "library.sqlite").exists())


if __name__ == "__main__":
    unittest.main()

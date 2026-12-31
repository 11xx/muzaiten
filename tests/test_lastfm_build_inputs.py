#!/usr/bin/env python3
"""Verify optional Last.fm build inputs stay out of CMakeCache, argv, and logs."""
from __future__ import annotations

import json
import os
import pathlib
import secrets
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
CMAKE = os.environ.get("MUZAITEN_TEST_CMAKE", shutil.which("cmake") or "cmake")


def make_sentinel(tag: str, extra: str = "") -> str:
    return f"MZT_{tag}_{secrets.token_hex(12)}{extra}"


def count_hits_text(text: str, sentinels: list[str]) -> int:
    return sum(text.count(s) for s in sentinels if s)


def count_hits_bytes(data: bytes, sentinels: list[str]) -> int:
    return sum(data.count(s.encode("utf-8")) for s in sentinels if s)


def scan_tree_excluding(root: pathlib.Path, sentinels: list[str], excluded: set[pathlib.Path]) -> dict[str, int]:
    """Return {relative_path: hit_count} for any non-excluded file containing a sentinel."""
    resolved_excluded = {p.resolve() for p in excluded}
    hits: dict[str, int] = {}
    for path in sorted(root.rglob("*")):
        if not path.is_file() or path.is_symlink():
            continue
        if path.resolve() in resolved_excluded:
            continue
        try:
            count = count_hits_bytes(path.read_bytes(), sentinels)
        except OSError:
            continue
        if count:
            hits[path.relative_to(root).as_posix()] = count
    return hits


class LastFmBuildInputsTest(unittest.TestCase):
    def setUp(self):
        base = pathlib.Path(os.environ.get("TMPDIR", tempfile.gettempdir()))
        base.mkdir(parents=True, exist_ok=True)
        self.tempdir = tempfile.TemporaryDirectory(prefix="muzaiten-lastfm-inputs-", dir=base)
        self.addCleanup(self.tempdir.cleanup)
        self.root = pathlib.Path(self.tempdir.name)
        os.chmod(self.root, 0o700)
        for name in ("home", "tmp", "xdg-cache", "xdg-config", "xdg-data", "xdg-state", "run", "ccache"):
            (self.root / name).mkdir()
        os.chmod(self.root / "run", 0o700)

    def clean_env(self, extra: dict[str, str] | None = None) -> dict[str, str]:
        env = {
            "PATH": "/usr/bin:/bin",
            "LANG": "C.UTF-8",
            "TZ": "UTC",
            "HOME": str(self.root / "home"),
            "TMPDIR": str(self.root / "tmp"),
            "XDG_CACHE_HOME": str(self.root / "xdg-cache"),
            "XDG_CONFIG_HOME": str(self.root / "xdg-config"),
            "XDG_DATA_HOME": str(self.root / "xdg-data"),
            "XDG_STATE_HOME": str(self.root / "xdg-state"),
            "XDG_RUNTIME_DIR": str(self.root / "run"),
            "QT_QPA_PLATFORM": "offscreen",
            "CCACHE_DIR": str(self.root / "ccache"),
        }
        if extra:
            env.update(extra)
        return env

    def run_cmake_configure(
        self,
        source: pathlib.Path,
        build: pathlib.Path,
        args: list[str] | None = None,
        env_extra: dict[str, str] | None = None,
    ) -> subprocess.CompletedProcess[str]:
        cmd = [CMAKE, "-S", str(source), "-B", str(build), "-G", "Ninja", "-DBUILD_TESTING=ON", *(args or [])]
        return subprocess.run(cmd, env=self.clean_env(env_extra), capture_output=True, text=True, timeout=60)

    def run_cmake_build_caller(self, build: pathlib.Path) -> pathlib.Path:
        res = subprocess.run(
            [CMAKE, "--build", str(build), "-j", "2", "--target", "test_lastfm_build_credentials"],
            env=self.clean_env(),
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(res.returncode, 0, "focused caller build failed")
        return build / "tests" / "test_lastfm_build_credentials"

    def make_isolated_source_view(self, dotenv_content: str) -> pathlib.Path:
        """Create an isolated checkout view with a synthetic .env (never touches repo .env)."""
        view = self.root / f"view-{secrets.token_hex(4)}"
        view.mkdir(mode=0o700)
        for entry in (
            "CMakeLists.txt",
            "cmake",
            "src",
            "third_party",
            "tools",
            "resources",
            "tests",
            "UNLICENSE",
            "README.md",
            "CHANGELOG.md",
        ):
            src_path = ROOT / entry
            if src_path.exists():
                (view / entry).symlink_to(src_path)
        shutil.copy2(ROOT / "Makefile", view / "Makefile")
        pkg = view / "packaging"
        pkg.mkdir()
        for child in (ROOT / "packaging").iterdir():
            if child.name == "build-release.sh":
                shutil.copy2(child, pkg / child.name)
            else:
                (pkg / child.name).symlink_to(child)
        dotenv = view / ".env"
        dotenv.write_text(dotenv_content, encoding="utf-8")
        os.chmod(dotenv, 0o600)
        return view

    def test_unconfigured_configured_and_empty_transitions_with_caller_check(self):
        build = self.root / "build-transitions"
        unrelated_val = "keep-unrelated-cache-value"

        # 1. Fresh unconfigured configure with a harmless unrelated cache key
        #    and a compiler launcher to verify muzaiten_lastfm_credentials opts out.
        cfg_args = [f"-DMUZAITEN_TEST_UNRELATED_CACHE:STRING={unrelated_val}"]
        ccache_bin = shutil.which("ccache")
        if ccache_bin:
            cfg_args.append(f"-DCMAKE_CXX_COMPILER_LAUNCHER={ccache_bin}")
        r_unconf = self.run_cmake_configure(ROOT, build, args=cfg_args)
        self.assertEqual(r_unconf.returncode, 0, f"unconfigured configure failed:\n{r_unconf.stderr}")
        self.assertIn("Last.fm default build credentials: disabled", r_unconf.stdout)

        cache_text = (build / "CMakeCache.txt").read_text(encoding="utf-8")
        self.assertNotIn("MUZAITEN_LASTFM_API_KEY", cache_text)
        self.assertNotIn("MUZAITEN_LASTFM_SHARED_SECRET", cache_text)
        self.assertIn("MUZAITEN_LASTFM_DEFAULT_CREDENTIALS_CONFIGURED:BOOL=OFF", cache_text)
        self.assertIn(f"MUZAITEN_TEST_UNRELATED_CACHE:STRING={unrelated_val}", cache_text)

        priv_dir = build / "private"
        priv_hdr = priv_dir / "LastFmBuildCredentials.h"
        self.assertEqual(stat.S_IMODE(priv_dir.stat().st_mode), 0o700)
        self.assertEqual(stat.S_IMODE(priv_hdr.stat().st_mode), 0o600)

        caller = self.run_cmake_build_caller(build)
        r_check = subprocess.run([str(caller), "--expect-disabled"], env=self.clean_env(), capture_output=True, text=True)
        self.assertEqual(r_check.returncode, 0, r_check.stderr)
        self.assertEqual(r_check.stdout.strip(), "lastfm-build-credentials: disabled")

        # 2. Warm reconfigure: empty -> configured (including backslash/quote escaping).
        key1 = make_sentinel("KEY", r'\"$')
        sec1 = make_sentinel("SEC", r'\\";')
        s1 = [key1, sec1]
        r_conf = self.run_cmake_configure(
            ROOT,
            build,
            env_extra={"MUZAITEN_LASTFM_API_KEY": key1, "MUZAITEN_LASTFM_SHARED_SECRET": sec1},
        )
        self.assertEqual(r_conf.returncode, 0, f"configured reconfigure failed (rc={r_conf.returncode})")
        self.assertIn("Last.fm default build credentials: enabled", r_conf.stdout)
        self.assertEqual(count_hits_text(r_conf.stdout + r_conf.stderr, s1), 0)

        # Safe diagnostic check via cmake -LA -N and cmake -L -N.
        r_la = subprocess.run([CMAKE, "-LA", "-N", str(build)], env=self.clean_env(), capture_output=True, text=True)
        self.assertEqual(r_la.returncode, 0)
        self.assertIn("MUZAITEN_LASTFM_DEFAULT_CREDENTIALS_CONFIGURED:BOOL=ON", r_la.stdout)
        self.assertNotIn("MUZAITEN_LASTFM_API_KEY", r_la.stdout)
        self.assertNotIn("MUZAITEN_LASTFM_SHARED_SECRET", r_la.stdout)
        self.assertEqual(count_hits_text(r_la.stdout + r_la.stderr, s1), 0)
        r_l = subprocess.run([CMAKE, "-L", "-N", str(build)], env=self.clean_env(), capture_output=True, text=True)
        self.assertEqual(r_l.returncode, 0)
        self.assertEqual(count_hits_text(r_l.stdout + r_l.stderr, s1), 0)

        # Unrelated cache value preserved.
        cache_text = (build / "CMakeCache.txt").read_text(encoding="utf-8")
        self.assertIn(f"MUZAITEN_TEST_UNRELATED_CACHE:STRING={unrelated_val}", cache_text)

        # No file in build tree outside private/LastFmBuildCredentials.h contains sentinels.
        leaks = scan_tree_excluding(build, s1, {priv_hdr})
        self.assertEqual(leaks, {}, f"sentinel leaked into build metadata: {sorted(leaks)}")

        # compile_commands.json: only LastFmCredentials.cpp references private/.
        cc_entries = json.loads((build / "compile_commands.json").read_text(encoding="utf-8"))
        private_dir_str = priv_dir.as_posix()
        private_consumers = [
            pathlib.Path(entry["file"]).name
            for entry in cc_entries
            if private_dir_str in entry.get("command", "")
        ]
        self.assertEqual(private_consumers, ["LastFmCredentials.cpp"])

        # build.ninja: muzaiten_lastfm_credentials opts out of compiler launchers
        # (ccache) while ordinary targets still receive the configured launcher.
        if ccache_bin:
            ninja_blocks = (build / "build.ninja").read_text(encoding="utf-8").split("\n\n")
            cred_block = next(b for b in ninja_blocks if "LastFmCredentials.cpp.o:" in b)
            caller_block = next(b for b in ninja_blocks if "test_lastfm_build_credentials.cpp.o:" in b)
            self.assertNotIn("LAUNCHER =", cred_block)
            self.assertIn(f"LAUNCHER = {ccache_bin}", caller_block)

        # Focused caller build verifies runtime reveal matches and binaries carry no plaintext.
        caller = self.run_cmake_build_caller(build)
        r_check = subprocess.run(
            [str(caller), "--expect-configured"],
            env=self.clean_env({"MUZAITEN_CHECK_API_KEY": key1, "MUZAITEN_CHECK_SHARED_SECRET": sec1}),
            capture_output=True,
            text=True,
        )
        self.assertEqual(r_check.returncode, 0, r_check.stderr)
        self.assertEqual(r_check.stdout.strip(), "lastfm-build-credentials: enabled match=pass")
        self.assertEqual(count_hits_text(r_check.stdout + r_check.stderr, s1), 0)

        # Compiled objects/archives/executables carry only XOR-obfuscated bytes, never plaintext.
        post_build_leaks = scan_tree_excluding(build, s1, {priv_hdr})
        self.assertEqual(post_build_leaks, {}, f"plaintext sentinel in built artifacts: {sorted(post_build_leaks)}")

        # 3. Warm reconfigure: configured -> empty clears header, status, and compiled caller.
        r_clear = self.run_cmake_configure(
            ROOT,
            build,
            env_extra={"MUZAITEN_LASTFM_API_KEY": "", "MUZAITEN_LASTFM_SHARED_SECRET": ""},
        )
        self.assertEqual(r_clear.returncode, 0, f"clear reconfigure failed:\n{r_clear.stderr}")
        self.assertIn("Last.fm default build credentials: disabled", r_clear.stdout)
        self.assertEqual(scan_tree_excluding(build, s1, set()), {})
        cache_text = (build / "CMakeCache.txt").read_text(encoding="utf-8")
        self.assertIn("MUZAITEN_LASTFM_DEFAULT_CREDENTIALS_CONFIGURED:BOOL=OFF", cache_text)
        self.assertIn(f"MUZAITEN_TEST_UNRELATED_CACHE:STRING={unrelated_val}", cache_text)

        caller = self.run_cmake_build_caller(build)
        r_check = subprocess.run([str(caller), "--expect-disabled"], env=self.clean_env(), capture_output=True, text=True)
        self.assertEqual(r_check.returncode, 0, r_check.stderr)
        self.assertEqual(r_check.stdout.strip(), "lastfm-build-credentials: disabled")

    def test_legacy_warm_cache_migration_scrubs_keys_and_preserves_unrelated_cache(self):
        build = self.root / "build-legacy"
        unrelated_val = "keep-across-legacy-migration"
        r_init = self.run_cmake_configure(
            ROOT, build, args=[f"-DMUZAITEN_TEST_UNRELATED_CACHE:STRING={unrelated_val}"]
        )
        self.assertEqual(r_init.returncode, 0, r_init.stderr)

        old_key = make_sentinel("LEGACY_KEY")
        old_sec = make_sentinel("LEGACY_SEC")
        old_sentinels = [old_key, old_sec]

        def inject_legacy_state():
            cache_path = build / "CMakeCache.txt"
            with cache_path.open("a", encoding="utf-8") as fh:
                fh.write(
                    "\n//Embedded default Last.fm API key\n"
                    f"MUZAITEN_LASTFM_API_KEY:STRING={old_key}\n\n"
                    "//Embedded default Last.fm shared secret\n"
                    f"MUZAITEN_LASTFM_SHARED_SECRET:STRING={old_sec}\n"
                )
            legacy_hdr = build / "generated" / "LastFmBuildCredentials.h"
            legacy_hdr.parent.mkdir(parents=True, exist_ok=True)
            legacy_hdr.write_text(
                f'#pragma once\n#define MUZAITEN_LASTFM_API_KEY "{old_key}"\n'
                f'#define MUZAITEN_LASTFM_SHARED_SECRET "{old_sec}"\n',
                encoding="utf-8",
            )

        # Legacy warm cache -> empty reconfigure.
        inject_legacy_state()
        r_mig_empty = self.run_cmake_configure(ROOT, build)
        self.assertEqual(r_mig_empty.returncode, 0, r_mig_empty.stderr)
        self.assertIn("Removed legacy cached Last.fm build credential entries", r_mig_empty.stdout)
        self.assertIn("Last.fm default build credentials: disabled", r_mig_empty.stdout)
        self.assertEqual(count_hits_text(r_mig_empty.stdout + r_mig_empty.stderr, old_sentinels), 0)
        self.assertFalse((build / "generated" / "LastFmBuildCredentials.h").exists())
        self.assertEqual(scan_tree_excluding(build, old_sentinels, set()), {})
        cache_text = (build / "CMakeCache.txt").read_text(encoding="utf-8")
        self.assertNotIn("MUZAITEN_LASTFM_API_KEY", cache_text)
        self.assertNotIn("MUZAITEN_LASTFM_SHARED_SECRET", cache_text)
        self.assertIn(f"MUZAITEN_TEST_UNRELATED_CACHE:STRING={unrelated_val}", cache_text)

        caller = self.run_cmake_build_caller(build)
        r_check = subprocess.run([str(caller), "--expect-disabled"], env=self.clean_env(), capture_output=True, text=True)
        self.assertEqual(r_check.returncode, 0, r_check.stderr)

        # Legacy warm cache -> configured reconfigure with fresh sentinels.
        inject_legacy_state()
        new_key = make_sentinel("NEW_KEY")
        new_sec = make_sentinel("NEW_SEC")
        new_sentinels = [new_key, new_sec]
        r_mig_conf = self.run_cmake_configure(
            ROOT,
            build,
            env_extra={"MUZAITEN_LASTFM_API_KEY": new_key, "MUZAITEN_LASTFM_SHARED_SECRET": new_sec},
        )
        self.assertEqual(r_mig_conf.returncode, 0, r_mig_conf.stderr)
        self.assertFalse((build / "generated" / "LastFmBuildCredentials.h").exists())
        self.assertEqual(scan_tree_excluding(build, old_sentinels, set()), {})
        self.assertEqual(scan_tree_excluding(build, new_sentinels, {build / "private" / "LastFmBuildCredentials.h"}), {})
        cache_text = (build / "CMakeCache.txt").read_text(encoding="utf-8")
        self.assertIn("MUZAITEN_LASTFM_DEFAULT_CREDENTIALS_CONFIGURED:BOOL=ON", cache_text)
        self.assertIn(f"MUZAITEN_TEST_UNRELATED_CACHE:STRING={unrelated_val}", cache_text)

        caller = self.run_cmake_build_caller(build)
        r_check = subprocess.run(
            [str(caller), "--expect-configured"],
            env=self.clean_env({"MUZAITEN_CHECK_API_KEY": new_key, "MUZAITEN_CHECK_SHARED_SECRET": new_sec}),
            capture_output=True,
            text=True,
        )
        self.assertEqual(r_check.returncode, 0, r_check.stderr)
        self.assertEqual(r_check.stdout.strip(), "lastfm-build-credentials: enabled match=pass")

    def test_error_handling_rejects_cli_cache_partial_and_invalid_values(self):
        # 1. Reject non-empty -DMUZAITEN_LASTFM_API_KEY=... and scrub from CMakeCache.txt.
        cli_key = make_sentinel("CLI_KEY")
        cli_sec = make_sentinel("CLI_SEC")
        for flag_form in ("untyped", "typed"):
            build = self.root / f"build-err-cli-{flag_form}"
            args = (
                [f"-DMUZAITEN_LASTFM_API_KEY={cli_key}", f"-DMUZAITEN_LASTFM_SHARED_SECRET={cli_sec}"]
                if flag_form == "untyped"
                else [f"-DMUZAITEN_LASTFM_API_KEY:STRING={cli_key}", f"-DMUZAITEN_LASTFM_SHARED_SECRET:STRING={cli_sec}"]
            )
            r = self.run_cmake_configure(ROOT, build, args=args)
            self.assertNotEqual(r.returncode, 0)
            self.assertIn("must not be passed via -D", r.stderr)
            self.assertEqual(count_hits_text(r.stdout + r.stderr, [cli_key, cli_sec]), 0)
            self.assertEqual(scan_tree_excluding(build, [cli_key, cli_sec], set()), {})

        # 2. Reject partial environment pairs without echoing values.
        part_key = make_sentinel("PART_KEY")
        partial_build = self.root / "build-err-key-only"
        old_header = partial_build / "generated/LastFmBuildCredentials.h"
        old_header.parent.mkdir(parents=True)
        old_header.write_text(part_key)
        r_key_only = self.run_cmake_configure(
            ROOT, partial_build, env_extra={"MUZAITEN_LASTFM_API_KEY": part_key}
        )
        self.assertNotEqual(r_key_only.returncode, 0)
        self.assertFalse(old_header.exists())
        self.assertIn("Incomplete Last.fm build credentials", r_key_only.stderr)
        self.assertEqual(count_hits_text(r_key_only.stdout + r_key_only.stderr, [part_key]), 0)

        part_sec = make_sentinel("PART_SEC")
        r_sec_only = self.run_cmake_configure(
            ROOT, self.root / "build-err-sec-only", env_extra={"MUZAITEN_LASTFM_SHARED_SECRET": part_sec}
        )
        self.assertNotEqual(r_sec_only.returncode, 0)
        self.assertIn("Incomplete Last.fm build credentials", r_sec_only.stderr)
        self.assertEqual(count_hits_text(r_sec_only.stdout + r_sec_only.stderr, [part_sec]), 0)

        # 3. Reject whitespace-only and control-character values without echoing values.
        r_ws = self.run_cmake_configure(
            ROOT,
            self.root / "build-err-ws",
            env_extra={"MUZAITEN_LASTFM_API_KEY": "   ", "MUZAITEN_LASTFM_SHARED_SECRET": "   "},
        )
        self.assertNotEqual(r_ws.returncode, 0)
        self.assertIn("contains only whitespace", " ".join(r_ws.stderr.split()))

        bad_ctrl = make_sentinel("CTRL") + "\nINJECT"
        r_ctrl = self.run_cmake_configure(
            ROOT,
            self.root / "build-err-ctrl",
            env_extra={"MUZAITEN_LASTFM_API_KEY": bad_ctrl, "MUZAITEN_LASTFM_SHARED_SECRET": part_sec},
        )
        self.assertNotEqual(r_ctrl.returncode, 0)
        self.assertIn("printable ASCII", " ".join(r_ctrl.stderr.split()))
        self.assertEqual(count_hits_text(r_ctrl.stdout + r_ctrl.stderr, [bad_ctrl, part_sec]), 0)

        # 4. Reject conflicting empty -D paired with non-empty env; accept empty -D when env is empty.
        r_conflict = self.run_cmake_configure(
            ROOT,
            self.root / "build-err-conflict",
            args=["-DMUZAITEN_LASTFM_API_KEY="],
            env_extra={"MUZAITEN_LASTFM_API_KEY": part_key, "MUZAITEN_LASTFM_SHARED_SECRET": part_sec},
        )
        self.assertNotEqual(r_conflict.returncode, 0)
        self.assertIn("Conflicting Last.fm build credential input", " ".join(r_conflict.stderr.split()))
        self.assertEqual(count_hits_text(r_conflict.stdout + r_conflict.stderr, [part_key, part_sec]), 0)

        b_empty_d = self.root / "build-ok-empty-d"
        r_empty_d = self.run_cmake_configure(
            ROOT, b_empty_d, args=["-DMUZAITEN_LASTFM_API_KEY=", "-DMUZAITEN_LASTFM_SHARED_SECRET="]
        )
        self.assertEqual(r_empty_d.returncode, 0, r_empty_d.stderr)
        cache_text = (b_empty_d / "CMakeCache.txt").read_text(encoding="utf-8")
        self.assertNotIn("MUZAITEN_LASTFM_API_KEY", cache_text)
        self.assertNotIn("MUZAITEN_LASTFM_SHARED_SECRET", cache_text)

    def test_makefile_reads_a_quoted_dotenv_like_the_release_script(self):
        key, secret = make_sentinel("QUOTED_KEY"), make_sentinel("QUOTED_SEC")
        view = self.make_isolated_source_view(
            f'MUZAITEN_LASTFM_API_KEY="{key}"\nMUZAITEN_LASTFM_SHARED_SECRET=\'{secret}\'\n'
        )
        received = self.root / "received.json"
        configure = self.root / "configure"
        configure.write_text(
            f"#!{sys.executable}\n"
            "import json, os\n"
            f"with open({str(received)!r}, 'w', encoding='utf-8') as fh:\n"
            "    json.dump([os.environ[name] for name in\n"
            "               ('MUZAITEN_LASTFM_API_KEY', 'MUZAITEN_LASTFM_SHARED_SECRET')], fh)\n",
            encoding="utf-8",
        )
        os.chmod(configure, 0o700)
        result = subprocess.run(
            ["make", "configure", f"BUILD_DIR={self.root / 'build-quoted'}", "COMPILER_CACHE=", f"CMAKE={configure}"],
            cwd=view,
            env=self.clean_env(),
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(json.loads(received.read_text(encoding="utf-8")) == [key, secret],
                        "the quotes around the values reached the configure step")

    def test_makefile_and_release_script_keep_credentials_out_of_argv_cache_and_build_env(self):
        s_key = make_sentinel("DOTENV_KEY")
        s_sec = make_sentinel("DOTENV_SEC")
        sentinels = [s_key, s_sec]
        view = self.make_isolated_source_view(
            f"MUZAITEN_LASTFM_API_KEY={s_key}\nMUZAITEN_LASTFM_SHARED_SECRET={s_sec}\n"
        )

        # Spy wrapper records cmake argv + whether build step inherited any Last.fm env vars.
        bin_dir = self.root / "spy-bin"
        bin_dir.mkdir(mode=0o700)
        spy = bin_dir / "cmake"
        spy.write_text(
            f"""#!{sys.executable}
import os, subprocess, sys
log = os.environ["SPY_LOG"]
is_build = len(sys.argv) > 1 and sys.argv[1] == "--build"
with open(log, "a", encoding="utf-8") as fh:
    fh.write("ARGV:" + " ".join(sys.argv) + "\\n")
    if is_build:
        leaked = int(bool(os.environ.get("MUZAITEN_LASTFM_API_KEY")) or bool(os.environ.get("MUZAITEN_LASTFM_SHARED_SECRET")))
        fh.write(f"BUILD_ENV_LEAK={{leaked}}\\n")
if is_build and os.environ.get("STOP_AT_BUILD") == "1":
    sys.exit(99)
sys.exit(subprocess.call([{CMAKE!r}, *sys.argv[1:]]))
""",
            encoding="utf-8",
        )
        os.chmod(spy, 0o700)
        spy_path = f"{bin_dir}:/usr/bin:/bin"

        # 1. `make build` (stopped at --build): configure gets creds via env, never argv; --build env is scrubbed.
        b_make = self.root / "build-make"
        log_make = self.root / "spy-make.log"
        r_make = subprocess.run(
            ["make", "build", f"BUILD_DIR={b_make}", "COMPILER_CACHE="],
            cwd=view,
            env=self.clean_env({"PATH": spy_path, "SPY_LOG": str(log_make), "STOP_AT_BUILD": "1"}),
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertNotEqual(r_make.returncode, 0)  # spy exits 99 on --build
        log_text = log_make.read_text(encoding="utf-8")
        self.assertIn("BUILD_ENV_LEAK=0", log_text)
        self.assertEqual(count_hits_text(log_text + r_make.stdout + r_make.stderr, sentinels), 0)
        self.assertEqual(scan_tree_excluding(b_make, sentinels, {b_make / "private" / "LastFmBuildCredentials.h"}), {})
        self.assertIn("MUZAITEN_LASTFM_DEFAULT_CREDENTIALS_CONFIGURED:BOOL=ON", (b_make / "CMakeCache.txt").read_text())

        # 2. `make prepare-landing` overrides .env to empty.
        log_land = self.root / "spy-landing.log"
        r_land = subprocess.run(
            ["make", "prepare-landing", f"BUILD_DIR={b_make}", "COMPILER_CACHE="],
            cwd=view,
            env=self.clean_env({"PATH": spy_path, "SPY_LOG": str(log_land), "STOP_AT_BUILD": "1"}),
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertNotEqual(r_land.returncode, 0)
        self.assertIn("BUILD_ENV_LEAK=0", log_land.read_text(encoding="utf-8"))
        self.assertEqual(scan_tree_excluding(b_make, sentinels, set()), {})
        self.assertIn("MUZAITEN_LASTFM_DEFAULT_CREDENTIALS_CONFIGURED:BOOL=OFF", (b_make / "CMakeCache.txt").read_text())

        # An explicit empty build environment must take precedence over maintainer defaults.
        r_make_empty = subprocess.run(
            ["make", "configure", f"BUILD_DIR={b_make}", "COMPILER_CACHE="],
            cwd=view,
            env=self.clean_env({"PATH": spy_path, "SPY_LOG": str(self.root / "spy-make-empty.log"),
                                "MUZAITEN_LASTFM_API_KEY": "", "MUZAITEN_LASTFM_SHARED_SECRET": ""}),
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(r_make_empty.returncode, 0, r_make_empty.stderr)
        self.assertEqual(scan_tree_excluding(b_make, sentinels, set()), {})

        # Reject populated Make arguments before any tool can inherit them in MAKEFLAGS.
        refused_log = self.root / "spy-make-refused.log"
        refused = subprocess.run(["make", "configure", f"BUILD_DIR={b_make}",
                                  f"MUZAITEN_LASTFM_API_KEY={s_key}"], cwd=view,
                                 env=self.clean_env({"PATH": spy_path, "SPY_LOG": str(refused_log)}),
                                 capture_output=True, text=True, timeout=60)
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("through the environment or .env", refused.stderr)
        self.assertFalse(refused_log.exists())
        self.assertEqual(count_hits_text(refused.stdout + refused.stderr, sentinels), 0)

        # 4. `packaging/build-release.sh` with synthetic .env (stopped at --build): no argv/cache/build-env leaks.
        b_rel = self.root / "build-release"
        log_rel = self.root / "spy-rel.log"
        r_rel = subprocess.run(
            ["bash", "packaging/build-release.sh"],
            cwd=view,
            env=self.clean_env({
                "PATH": spy_path,
                "SPY_LOG": str(log_rel),
                "STOP_AT_BUILD": "1",
                "BUILD_DIR": str(b_rel),
                "DEV_PKGBUILD": "1",
                "JOBS": "2",
            }),
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(r_rel.returncode, 99, f"unexpected release rc={r_rel.returncode}\n{r_rel.stderr}")
        rel_log_text = log_rel.read_text(encoding="utf-8")
        self.assertIn("BUILD_ENV_LEAK=0", rel_log_text)
        self.assertIn("Embedding Last.fm application credentials", r_rel.stdout)
        self.assertEqual(count_hits_text(rel_log_text + r_rel.stdout + r_rel.stderr, sentinels), 0)
        self.assertEqual(scan_tree_excluding(b_rel, sentinels, {b_rel / "private" / "LastFmBuildCredentials.h"}), {})
        self.assertIn("MUZAITEN_LASTFM_DEFAULT_CREDENTIALS_CONFIGURED:BOOL=ON", (b_rel / "CMakeCache.txt").read_text())

        # 5. `packaging/build-release.sh` explicit empty env overrides synthetic .env.
        log_rel_empty = self.root / "spy-rel-empty.log"
        r_rel_empty = subprocess.run(
            ["bash", "packaging/build-release.sh"],
            cwd=view,
            env=self.clean_env({
                "PATH": spy_path,
                "SPY_LOG": str(log_rel_empty),
                "STOP_AT_BUILD": "1",
                "BUILD_DIR": str(b_rel),
                "DEV_PKGBUILD": "1",
                "JOBS": "2",
                "MUZAITEN_LASTFM_API_KEY": "",
                "MUZAITEN_LASTFM_SHARED_SECRET": "",
            }),
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(r_rel_empty.returncode, 99, r_rel_empty.stderr)
        self.assertIn("No Last.fm credentials provided", r_rel_empty.stdout)
        self.assertEqual(scan_tree_excluding(b_rel, sentinels, set()), {})
        self.assertIn("MUZAITEN_LASTFM_DEFAULT_CREDENTIALS_CONFIGURED:BOOL=OFF", (b_rel / "CMakeCache.txt").read_text())

        # 6. `packaging/build-release.sh` rejects partial caller credentials with exit 2 and zero leakage.
        r_rel_part = subprocess.run(
            ["bash", "packaging/build-release.sh"],
            cwd=view,
            env=self.clean_env({
                "PATH": spy_path,
                "SPY_LOG": str(self.root / "spy-rel-part.log"),
                "STOP_AT_BUILD": "1",
                "BUILD_DIR": str(b_rel),
                "DEV_PKGBUILD": "1",
                "MUZAITEN_LASTFM_API_KEY": s_key,
                "MUZAITEN_LASTFM_SHARED_SECRET": "",
            }),
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(r_rel_part.returncode, 2)
        self.assertEqual(count_hits_text(r_rel_part.stdout + r_rel_part.stderr, sentinels), 0)


if __name__ == "__main__":
    unittest.main()

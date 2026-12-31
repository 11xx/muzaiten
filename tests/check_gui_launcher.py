#!/usr/bin/env python3
"""Verify Umber launches, selector compatibility, and offline launcher commands."""

from __future__ import annotations

import errno
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


if len(sys.argv) < 2:
    sys.stderr.write("Usage: check_gui_launcher.py <path-to-muzaiten-binary>\n")
    sys.exit(2)

BINARY = Path(sys.argv.pop(1)).resolve()


def install_binary_copy(src: Path, dst: Path) -> None:
    """Place muzaiten inside the scratch dir so /proc/self/exe resolves siblings there."""
    try:
        os.link(src, dst)
    except OSError as exc:
        if exc.errno != errno.EXDEV:
            raise
        shutil.copy2(src, dst)
        dst.chmod(0o755)


class GuiLauncherTest(unittest.TestCase):
    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="muzaiten-gui-launcher-")
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        self.bin_dir = self.root / "bin"
        self.bin_dir.mkdir()
        self.front = self.bin_dir / "muzaiten"
        install_binary_copy(BINARY, self.front)

        self.home = self.root / "home"
        self.home.mkdir()
        self.xdg_config = self.root / "xdg-config"
        self.xdg_config.mkdir()
        self.record = self.root / "launched.json"

        # An upgrade can leave the retired executable next to the launcher.
        trap = self.bin_dir / "muzaiten-desktop"
        trap.write_text('#!/bin/sh\necho invoked > "$MUZAITEN_QT_TRAP"\nexit 93\n')
        trap.chmod(0o755)
        self.trap_record = self.root / "qt-invoked"
        self.install_shim("muzaiten-umber", "umber")

        self.env = {
            "PATH": str(self.bin_dir),
            "MUZAITEN_QT_TRAP": str(self.trap_record),
            "HOME": str(self.home),
            "XDG_CONFIG_HOME": str(self.xdg_config),
            "MUZAITEN_SHIM_RECORD": str(self.record),
            "DISPLAY": "",
            "WAYLAND_DISPLAY": "",
        }
        # Preserve dynamic loader search paths if needed in custom environments.
        for key in ("LD_LIBRARY_PATH", "QT_PLUGIN_PATH"):
            if key in os.environ:
                self.env[key] = os.environ[key]

    def install_shim(self, name: str, tag: str, directory: Path | None = None) -> Path:
        shim = (directory or self.bin_dir) / name
        shim.write_text(
            "#!/usr/bin/python3\n"
            "import json, os, sys\n"
            f"payload = {{'target': {tag!r}, 'exe': {name!r}, 'pid': os.getpid(), 'args': sys.argv[1:]}}\n"
            "with open(os.environ['MUZAITEN_SHIM_RECORD'], 'w', encoding='utf-8') as f:\n"
            "    json.dump(payload, f)\n"
            "if '--startup-probe' in sys.argv:\n"
            "    assert os.environ['MUZAITEN_REFUSE_SECOND_INSTANCE'] == '1'\n"
            "    phases = [{'phase': 'runtime_ready', 'ok': True, 'ms': 8}]\n"
            "    if '--input' in sys.argv:\n"
            "        phases.append({'phase': 'first_input_handled', 'ok': True, 'ms': 12})\n"
            "    print(json.dumps({'ok': True, 'phases': phases}))\n"
            "else:\n"
            f"    print('launched ' + {name!r})\n",
            encoding="utf-8",
        )
        shim.chmod(0o755)
        return shim

    def run_cli(
        self,
        *args: str,
        env_extra: dict[str, str] | None = None,
        cwd: Path | None = None,
    ) -> subprocess.CompletedProcess[str]:
        if self.record.exists():
            self.record.unlink()
        env = dict(self.env)
        if env_extra:
            env.update(env_extra)
        result = subprocess.run(
            [str(self.front), *args],
            env=env,
            cwd=str(cwd or self.root),
            text=True,
            capture_output=True,
            timeout=10,
        )
        self.assertFalse(self.trap_record.exists(), "retired desktop was invoked")
        return result

    def read_launch(self) -> dict:
        self.assertTrue(self.record.exists(), "expected a GUI shim to be executed")
        return json.loads(self.record.read_text(encoding="utf-8"))

    def test_default_gui_launches_umber_with_forwarded_flags(self) -> None:
        state_root = str(self.root / "profile-default")
        res = self.run_cli("gui", "--state-root", state_root, "--no-tray")
        self.assertEqual(res.returncode, 0, res.stderr)
        data = self.read_launch()
        self.assertEqual(data["target"], "umber")
        self.assertEqual(data["exe"], "muzaiten-umber")
        self.assertEqual(data["args"], ["--state-root", state_root, "--no-tray"])

    def test_cli_flag_umber_space_separated(self) -> None:
        state_root = str(self.root / "profile-umber")
        res = self.run_cli("gui", "--ui", "umber", "--state-root", state_root, "--no-tray")
        self.assertEqual(res.returncode, 0, res.stderr)
        data = self.read_launch()
        self.assertEqual(data["target"], "umber")
        self.assertEqual(data["exe"], "muzaiten-umber")
        self.assertEqual(data["args"], ["--state-root", state_root, "--no-tray"])

    def test_cli_flag_umber_equals_form(self) -> None:
        state_root = str(self.root / "profile-eq")
        res = self.run_cli("--state-root", state_root, "gui", "--ui=UMBER", "--theme", "dark")
        self.assertEqual(res.returncode, 0, res.stderr)
        data = self.read_launch()
        self.assertEqual(data["target"], "umber")
        self.assertEqual(data["args"], ["--state-root", state_root, "--theme", "dark"])

    def test_env_var_and_cli_override(self) -> None:
        res = self.run_cli("gui", "--no-tray", env_extra={"MUZAITEN_UI": "  Umber  "})
        self.assertEqual(res.returncode, 0, res.stderr)
        data = self.read_launch()
        self.assertEqual(data["target"], "umber")
        self.assertEqual(data["args"], ["--no-tray"])

        res_override = self.run_cli("gui", "--ui", "umber", "--no-tray", env_extra={"MUZAITEN_UI": "bogus"})
        self.assertEqual(res_override.returncode, 0, res_override.stderr)
        data_override = self.read_launch()
        self.assertEqual(data_override["target"], "umber")
        self.assertEqual(data_override["args"], ["--no-tray"])

    def test_config_file_precedence_and_profile_resolution(self) -> None:
        # 1. --state-root <root>/config/muzaiten.conf with [ui] section and comments.
        profile_root = self.root / "profile-conf"
        conf_dir = profile_root / "config"
        conf_dir.mkdir(parents=True)
        (conf_dir / "muzaiten.conf").write_text(
            "# comment line\n"
            "; another comment\n"
            "[paths]\n"
            "data = /ignored\n"
            "[ui]\n"
            "ui = umber # inline comment\n",
            encoding="utf-8",
        )

        res_conf = self.run_cli("gui", "--state-root", str(profile_root), "--no-tray")
        self.assertEqual(res_conf.returncode, 0, res_conf.stderr)
        data_conf = self.read_launch()
        self.assertEqual(data_conf["target"], "umber")
        self.assertEqual(data_conf["args"], ["--state-root", str(profile_root), "--no-tray"])

        # 2. MUZAITEN_UI=qt overrides config.
        res_env = self.run_cli(
            "gui", "--state-root", str(profile_root), env_extra={"MUZAITEN_UI": "qt"}
        )
        self.assertEqual(res_env.returncode, 2, res_env.stderr)
        self.assertIn("MUZAITEN_UI", res_env.stderr)
        self.assertFalse(self.record.exists())

        # 3. --ui umber overrides both MUZAITEN_UI=qt and config.
        res_cli = self.run_cli(
            "gui", "--state-root", str(profile_root), "--ui", "umber", env_extra={"MUZAITEN_UI": "qt"}
        )
        self.assertEqual(res_cli.returncode, 0, res_cli.stderr)
        self.assertEqual(self.read_launch()["target"], "umber")

        # 4. --config-dir honors custom config dir with unsectioned key.
        custom_cfg = self.root / "custom-cfg"
        custom_cfg.mkdir()
        (custom_cfg / "muzaiten.conf").write_text("ui = umber\n", encoding="utf-8")
        res_cfgdir = self.run_cli("gui", "--config-dir", str(custom_cfg))
        self.assertEqual(res_cfgdir.returncode, 0, res_cfgdir.stderr)
        self.assertEqual(self.read_launch()["target"], "umber")

        # 5. --dev-state honors <cwd>/dev-state/config/muzaiten.conf.
        dev_cwd = self.root / "dev-work"
        dev_cfg = dev_cwd / "dev-state" / "config"
        dev_cfg.mkdir(parents=True)
        (dev_cfg / "muzaiten.conf").write_text("[general]\nui = \"umber\"\n", encoding="utf-8")
        res_dev = self.run_cli("gui", "--dev-state", cwd=dev_cwd)
        self.assertEqual(res_dev.returncode, 0, res_dev.stderr)
        self.assertEqual(self.read_launch()["target"], "umber")

        # 6. XDG_CONFIG_HOME/muzaiten/muzaiten.conf works with bare graphical launch.
        xdg_mzt = self.xdg_config / "muzaiten"
        xdg_mzt.mkdir(parents=True)
        (xdg_mzt / "muzaiten.conf").write_text("ui = umber\n", encoding="utf-8")
        res_xdg = self.run_cli(env_extra={"DISPLAY": ":synthetic"})
        self.assertEqual(res_xdg.returncode, 0, res_xdg.stderr)
        self.assertEqual(self.read_launch()["target"], "umber")

    def test_open_without_files_launches_the_desktop(self) -> None:
        res = self.run_cli("open", env_extra={"DISPLAY": ":synthetic"})
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(self.read_launch()["args"], [])
        self.assertEqual(self.run_cli("open").returncode, 1)
        self.assertFalse(self.record.exists())

    def test_bare_graphical_ui_flag(self) -> None:
        state_root = str(self.root / "bare-profile")
        res_default = self.run_cli(env_extra={"DISPLAY": ":synthetic"})
        self.assertEqual(res_default.returncode, 0, res_default.stderr)
        self.assertEqual(self.read_launch()["target"], "umber")

        res_space = self.run_cli("--ui", "umber", "--state-root", state_root, env_extra={"DISPLAY": ":synthetic"})
        self.assertEqual(res_space.returncode, 0, res_space.stderr)
        data_space = self.read_launch()
        self.assertEqual(data_space["target"], "umber")
        self.assertEqual(data_space["args"], ["--state-root", state_root])

        res_eq = self.run_cli("--state-root", state_root, "--ui=umber", env_extra={"WAYLAND_DISPLAY": "wayland-0"})
        self.assertEqual(res_eq.returncode, 0, res_eq.stderr)
        data_eq = self.read_launch()
        self.assertEqual(data_eq["target"], "umber")
        self.assertEqual(data_eq["args"], ["--state-root", state_root])

    def test_invalid_values_exit_two_with_stderr_diagnostic(self) -> None:
        # Invalid --ui flag
        res_flag = self.run_cli("gui", "--ui", "bogus")
        self.assertEqual(res_flag.returncode, 2)
        self.assertIn("--ui", res_flag.stderr)
        self.assertIn("umber", res_flag.stderr)
        self.assertFalse(self.record.exists())

        res_flag_eq = self.run_cli("gui", "--ui=bogus")
        self.assertEqual(res_flag_eq.returncode, 2)
        self.assertIn("--ui", res_flag_eq.stderr)
        self.assertFalse(self.record.exists())

        res_missing = self.run_cli("gui", "--ui")
        self.assertEqual(res_missing.returncode, 2)
        self.assertIn("--ui", res_missing.stderr)
        self.assertFalse(self.record.exists())

        # Invalid MUZAITEN_UI
        res_env = self.run_cli("gui", env_extra={"MUZAITEN_UI": "bogus"})
        self.assertEqual(res_env.returncode, 2)
        self.assertIn("MUZAITEN_UI", res_env.stderr)
        self.assertIn("umber", res_env.stderr)
        self.assertFalse(self.record.exists())

        # Invalid muzaiten.conf
        bad_cfg = self.root / "bad-cfg"
        bad_cfg.mkdir()
        (bad_cfg / "muzaiten.conf").write_text("ui = bogus\n", encoding="utf-8")
        res_conf = self.run_cli("gui", "--config-dir", str(bad_cfg))
        self.assertEqual(res_conf.returncode, 2)
        self.assertIn("muzaiten.conf", res_conf.stderr)
        self.assertIn("umber", res_conf.stderr)
        self.assertFalse(self.record.exists())

    def test_gui_help_mentions_ui_and_does_not_launch(self) -> None:
        res = self.run_cli("gui", "--help", env_extra={"MUZAITEN_UI": "bogus"})
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("--ui", res.stdout)
        self.assertIn("MUZAITEN_UI", res.stdout)
        self.assertIn("muzaiten.conf", res.stdout)
        self.assertFalse(self.record.exists())

    def test_gui_help_lists_umber_options(self) -> None:
        res = self.run_cli("gui", "--ui", "umber", "--help")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertFalse(self.record.exists())
        options = [line.split()[0] for line in res.stdout.splitlines() if line.startswith("  --")]
        for flag in ("--verbose", "--no-tray", "--runtime-socket", "--version", "--check-storage",
                     "--tray", "--attach-runtime", "--start-runtime", "--startup-probe", "--samples",
                     "--input", "--json", "--no-start-runtime", "--socket", "--protocol"):
            self.assertEqual(options.count(flag), 1, flag)
        for obsolete in ("qt", "muzaiten-desktop", "--legacy-adoption", "--checkpoint-restore", "--recovery-folder"):
            self.assertNotIn(obsolete, res.stdout.lower())

    def test_gui_forwards_runtime_and_profile_options_without_translation(self) -> None:
        for flags in (
            ["--tray"], ["--attach-runtime", "--start-runtime"],
            ["--no-tray", "--runtime-socket", str(self.root / "runtime socket")],
            ["--no-start-runtime"], ["--socket", str(self.root / "attached")],
            ["--state-dir", "relative state", "--data-dir=relative-data", "--cache-dir", "~/cache"],
        ):
            with self.subTest(flags=flags):
                res = self.run_cli("gui", "--ui", "umber", *flags)
                self.assertEqual(res.returncode, 0, res.stderr)
                data = self.read_launch()
                self.assertEqual(data["target"], "umber")
                self.assertEqual(data["args"], flags)

    def test_explicit_qt_never_launches(self) -> None:
        for args, env, source in (
            (("gui", "--ui", "qt"), {"MUZAITEN_UI": "umber"}, "--ui"),
            (("gui", "--ui=Qt"), {}, "--ui"),
            (("--ui=qt",), {"DISPLAY": ":synthetic"}, "--ui"),
            (("gui",), {"MUZAITEN_UI": " QT "}, "MUZAITEN_UI"),
            ((), {"DISPLAY": ":synthetic", "MUZAITEN_UI": "qt"}, "MUZAITEN_UI"),
        ):
            with self.subTest(args=args, env=env):
                res = self.run_cli(*args, env_extra=env)
                self.assertEqual(res.returncode, 2, res.stderr)
                self.assertIn(source, res.stderr)
                self.assertIn("qt", res.stderr.lower())
                self.assertIn("umber", res.stderr)
                self.assertFalse(self.record.exists())

    def test_configured_qt_warns_once_without_rewriting(self) -> None:
        profile = self.root / "selected"
        config = profile / "config" / "muzaiten.conf"
        config.parent.mkdir(parents=True)
        original = b'[ui]\nui = "Qt" ; retained\n'
        config.write_bytes(original)
        before = config.stat()
        for args, env in (
            (("--state-root", str(profile), "gui"), {}),
            (("gui", "--config-dir=" + str(config.parent)), {}),
            (("gui",), {"MUZAITEN_CONFIG_DIR": str(config.parent)}),
            ((), {"DISPLAY": ":synthetic", "MUZAITEN_STATE_ROOT": str(profile)}),
        ):
            with self.subTest(args=args, env=env):
                res = self.run_cli(*args, env_extra=env)
                self.assertEqual(res.returncode, 0, res.stderr)
                self.assertEqual(self.read_launch()["target"], "umber")
                self.assertEqual(res.stderr.count("ui=qt"), 1, res.stderr)
                self.assertIn("umber", res.stderr)
        for args, env in ((("gui", "--ui=umber"), {}), (("gui",), {"MUZAITEN_UI": "umber"})):
            res = self.run_cli(*args, "--state-root", str(profile), env_extra=env)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertNotIn("ui=qt", res.stderr)
        self.assertEqual(config.read_bytes(), original)
        self.assertEqual(config.stat().st_mtime_ns, before.st_mtime_ns)

    def test_obsolete_recovery_options_offer_offline_inspection(self) -> None:
        for flags, guidance in (
            (["--legacy-adoption"], "legacy-bridge inspect"),
            (["--checkpoint-restore"], "checkpoint discover"),
            (["--recovery-folder", str(self.root / "private folder")], "checkpoint discover"),
            (["--recovery-folder=private"], "checkpoint discover"),
        ):
            with self.subTest(flags=flags):
                res = self.run_cli("gui", *flags)
                self.assertEqual(res.returncode, 2, res.stderr)
                self.assertIn(flags[0].split("=")[0], res.stderr)
                self.assertIn(guidance, res.stderr)
                self.assertFalse(self.record.exists())

    def test_check_storage_uses_selected_profile_without_desktop(self) -> None:
        (self.bin_dir / "muzaiten-umber").unlink()
        profile = self.root / "selected"
        data = self.root / "custom data"
        data.mkdir()
        library = data / "library.sqlite"
        library.write_bytes(b"invalid SQLite database")
        res = self.run_cli("--state-root", str(profile), "gui", "--ui=umber", "--check-storage",
                           "--data-dir", str(data))
        self.assertEqual(res.returncode, 2, res.stderr)
        self.assertEqual(json.loads(res.stdout)["code"], "storage_unavailable")
        self.assertEqual(library.read_bytes(), b"invalid SQLite database")
        for args in (("--state-root", str(profile), "gui"), ("gui", "--state-root=" + str(profile))):
            res = self.run_cli(*args, "--check-storage", env_extra={"MUZAITEN_STATE_ROOT": str(self.root / "other")})
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertTrue(json.loads(res.stdout)["ok"])
            self.assertTrue((profile / "data").is_dir())
            self.assertFalse((self.root / "other").exists())
        self.assertFalse(self.record.exists())

    def test_check_storage_is_exclusive(self) -> None:
        for flags in (["--startup-probe"], ["--tray"], ["--attach-runtime"], ["--runtime-socket", "socket"],
                      ["--check-storage"], ["--json"], ["--help"], ["unexpected"]):
            with self.subTest(flags=flags):
                res = self.run_cli("gui", "--check-storage", *flags)
                self.assertEqual(res.returncode, 2, res.stderr)
                self.assertIn("--check-storage", res.stderr)
                self.assertFalse(self.record.exists())

    def test_non_gui_command_ignores_desktop_preference(self) -> None:
        res = self.run_cli("--version", env_extra={"MUZAITEN_UI": "qt"})
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertTrue(res.stdout.startswith("muzaiten "))
        self.assertFalse(self.record.exists())

    def test_non_gui_command_rejects_ui_flag(self) -> None:
        for argv in (("status", "--ui", "umber"), ("--ui=umber", "status"), ("--ui", "umber")):
            res = self.run_cli(*argv)
            self.assertEqual(res.returncode, 2, (argv, res.stdout, res.stderr))
            self.assertIn("muzaiten gui", res.stderr, (argv, res.stderr))
            self.assertFalse(self.record.exists())

    def test_missing_executable_reports_target_and_exits_one(self) -> None:
        (self.bin_dir / "muzaiten-umber").unlink()
        default = self.run_cli("gui")
        self.assertEqual(default.returncode, 1)
        self.assertIn("muzaiten-umber", default.stderr)
        self.assertFalse(self.record.exists())
        res = self.run_cli("gui", "--ui", "umber")
        self.assertEqual(res.returncode, 1)
        self.assertIn("muzaiten-umber", res.stderr)
        self.assertIn("GUI is not installed", res.stderr)

    def test_startup_probe_aggregates_umber_samples(self) -> None:
        profile = str(self.root / "probe")
        res = self.run_cli("--state-root", profile, "gui", "--ui", "umber", "--startup-probe",
                           "--input", "--json", "--samples", "2", "--attach-runtime")
        self.assertEqual(res.returncode, 0, res.stderr)
        report = json.loads(res.stdout)
        self.assertTrue(report["ok"])
        self.assertEqual(len(report["samples"]), 2)
        self.assertEqual(report["median_ms"], 8)
        self.assertEqual(report["median_phases_ms"], {"runtime_ready": 8, "first_input_handled": 12})
        self.assertEqual(self.read_launch()["args"], [
            "--state-root", profile, "--startup-probe", "--input", "--attach-runtime", "--no-tray",
        ])
        for count in ("0", "21", "bad"):
            res = self.run_cli("gui", "--startup-probe", "--samples", count)
            self.assertEqual(res.returncode, 2, res.stderr)
            self.assertFalse(self.record.exists())

    def test_umber_verbose_flag_forwarded(self) -> None:
        state_root = str(self.root / "profile-verbose")
        res = self.run_cli("gui", "--ui", "umber", "--state-root", state_root, "--verbose")
        self.assertEqual(res.returncode, 0, res.stderr)
        data = self.read_launch()
        self.assertEqual(data["target"], "umber")
        self.assertEqual(data["exe"], "muzaiten-umber")
        self.assertEqual(data["args"], ["--state-root", state_root, "--verbose"])


if __name__ == "__main__":
    unittest.main(verbosity=2)

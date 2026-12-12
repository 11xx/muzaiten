#!/usr/bin/env python3
"""Verify `muzaiten gui --ui qt|umber` frontend selection, precedence, and errors."""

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

        self.install_shim("muzaiten-desktop", "qt")
        self.install_shim("muzaiten-umber", "umber")

        self.env = {
            "PATH": "/usr/bin:/bin",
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
            f"print('launched ' + {name!r})\n",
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
        return subprocess.run(
            [str(self.front), *args],
            env=env,
            cwd=str(cwd or self.root),
            text=True,
            capture_output=True,
            timeout=10,
        )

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

        res_override = self.run_cli("gui", "--ui", "qt", "--no-tray", env_extra={"MUZAITEN_UI": "umber"})
        self.assertEqual(res_override.returncode, 0, res_override.stderr)
        data_override = self.read_launch()
        self.assertEqual(data_override["target"], "qt")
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
        self.assertEqual(res_env.returncode, 0, res_env.stderr)
        self.assertEqual(self.read_launch()["target"], "qt")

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
        self.assertIn("qt", res_flag.stderr)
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
        self.assertIn("qt", res_env.stderr)
        self.assertIn("umber", res_env.stderr)
        self.assertFalse(self.record.exists())

        # Invalid muzaiten.conf
        bad_cfg = self.root / "bad-cfg"
        bad_cfg.mkdir()
        (bad_cfg / "muzaiten.conf").write_text("ui = bogus\n", encoding="utf-8")
        res_conf = self.run_cli("gui", "--config-dir", str(bad_cfg))
        self.assertEqual(res_conf.returncode, 2)
        self.assertIn("muzaiten.conf", res_conf.stderr)
        self.assertIn("qt", res_conf.stderr)
        self.assertIn("umber", res_conf.stderr)
        self.assertFalse(self.record.exists())

    def test_gui_help_mentions_ui_and_does_not_launch(self) -> None:
        res = self.run_cli("gui", "--help", env_extra={"MUZAITEN_UI": "bogus"})
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("--ui", res.stdout)
        self.assertIn("MUZAITEN_UI", res.stdout)
        self.assertIn("muzaiten.conf", res.stdout)
        self.assertFalse(self.record.exists())

    def test_gui_help_scopes_flags_by_frontend(self) -> None:
        res = self.run_cli("gui", "--ui", "umber", "--help")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertFalse(self.record.exists())
        sections = {}
        heading = ""
        for line in res.stdout.splitlines():
            if line.endswith(":") and not line.startswith(" "):
                heading = line[:-1]
            elif line.startswith("  --"):
                sections.setdefault(line.split()[0], []).append(heading)

        expected = {
            "Qt and Umber": ("--verbose", "--no-tray", "--runtime-socket", "--version"),
            "Qt only": (
                "--check-storage", "--tray", "--attach-runtime", "--start-runtime",
                "--startup-probe", "--samples", "--input", "--json",
                "--legacy-adoption", "--checkpoint-restore", "--recovery-folder",
            ),
            "Umber only": ("--no-start-runtime", "--socket"),
        }
        for scope, flags in expected.items():
            for flag in flags:
                with self.subTest(flag=flag):
                    self.assertEqual(sections.get(flag), [scope])

    def test_gui_forwards_frontend_options_without_translation(self) -> None:
        for target in ("qt", "umber"):
            for flags in (
                ["--check-storage"], ["--tray"], ["--attach-runtime", "--start-runtime"],
                ["--no-tray", "--runtime-socket", str(self.root / "runtime socket")],
                ["--no-start-runtime"],
            ):
                with self.subTest(target=target, flags=flags):
                    res = self.run_cli("gui", "--ui", target, *flags)
                    self.assertEqual(res.returncode, 0, res.stderr)
                    data = self.read_launch()
                    self.assertEqual(data["target"], target)
                    self.assertEqual(data["args"], flags)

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

    def test_startup_probe_rejected_for_umber(self) -> None:
        res = self.run_cli("gui", "--ui", "umber", "--startup-probe")
        self.assertEqual(res.returncode, 2)
        self.assertIn("--startup-probe", res.stderr)
        self.assertIn("--ui qt", res.stderr)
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

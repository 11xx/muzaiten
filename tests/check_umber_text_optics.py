"""Compare offscreen CPU text rendering with explicit references across palettes.

Run with python3 tests/check_umber_text_optics.py build/muzaiten-umber.
"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def check(binary, base):
    env = dict(PATH=os.environ["PATH"], HOME=str(base), LANG="C.UTF-8",
               XDG_RUNTIME_DIR=str(base), TMPDIR=str(base), SDL_VIDEO_DRIVER="dummy",
               MUZAITEN_STATE_ROOT=str(base / "profile"), MUZAITEN_DEMO_SILENT_AUDIO="1")

    def capture(theme, expected, gamma=None, contrast=None):
        options = env.copy()
        if gamma is not None:
            options["MUZAITEN_TEXT_GAMMA"] = gamma
        if contrast is not None:
            options["MUZAITEN_TEXT_CONTRAST"] = contrast
        image = base / "frame.png"
        image.unlink(missing_ok=True)
        run = subprocess.run(
            # Search shows no playing song, whose marker moves between two captures.
            ["dbus-run-session", "--", binary, "--backend", "cpu", "--demo-fixture",
             "--view", "search", "--theme", theme, "--verbose", "--capture", image],
            cwd=base, env=options, check=True, stderr=subprocess.PIPE, text=True, timeout=30)
        assert f"optics=(gamma={expected[0]:.2f},contrast={expected[1]:.2f})" in run.stderr, run.stderr
        return image.read_bytes()

    defaults, neutral = (1.6, 0.35), (1.0, 0.0)
    for theme in ("light", "dark"):
        reference = capture(theme, defaults, *map(str, defaults))
        assert capture(theme, defaults) == reference
        assert capture(theme, neutral, *map(str, neutral)) != reference
        assert capture(theme, defaults, "nan", "1.1") == reference
        assert capture(theme, defaults, "3.1", "-0.1") == reference
        assert capture(theme, defaults, "2.2junk", "0.8px") == reference
        assert capture(theme, (2.2, defaults[1]), "2.2", "inf") == capture(
            theme, (2.2, defaults[1]), "2.2")
        assert capture(theme, (defaults[0], 0.7), "", "0.7") == capture(
            theme, (defaults[0], 0.7), None, "0.7")


if __name__ == "__main__":
    cache = Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache")) / "muzaiten"
    cache.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=cache, prefix="optics-") as scratch:
        check(Path(sys.argv[1]).absolute(), Path(scratch))

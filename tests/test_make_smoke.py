"""The smoke target opens the desktop only inside the private test session."""
import os
from pathlib import Path
import shlex
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]


class MakeSmokeTest(unittest.TestCase):
    def test_smoke_never_uses_the_developers_profile(self):
        env = {key: value for key, value in os.environ.items() if key not in ("MAKEFLAGS", "MFLAGS")}
        # -n prints the recipe without running it.
        recipe = subprocess.check_output(["make", "-n", "--no-print-directory", "smoke", "BUILD_DIR=out"],
                                         cwd=ROOT, env=env, text=True)
        launch = shlex.split(recipe.split(";")[0])
        self.assertEqual(launch[:2], ["tools/test-session", "out"])
        self.assertIn("SDL_VIDEO_DRIVER=offscreen", launch)
        self.assertEqual(launch[-2:], [str(ROOT / "out/muzaiten"), "gui"])


if __name__ == "__main__":
    unittest.main()

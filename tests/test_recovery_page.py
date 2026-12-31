"""What the recovery page is told about a folder of copies."""

from contextlib import contextmanager
from pathlib import Path
import subprocess
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent / "bridge"))
import check_playable_at_once as base

NO_WATCHES = Path(sys.argv.pop(1)).resolve()
until = base.until


class RecoveryPage(unittest.TestCase):
    def setUp(self):
        self.trial = Path(self.enterContext(base.tempfile.TemporaryDirectory(prefix="recovery-page-")))
        self.env, self.root, self.socket = base.isolated_env(self.trial)
        self.env["MUZAITEN_STORE_GENERATION"] = "core"
        self.root.chmod(0o700)
        self.archive = self.trial / "archive"
        self.archive.mkdir(mode=0o700)

    @contextmanager
    def runtime(self, **changes):
        with (self.trial / "runtime.log").open("ab") as log:
            process = subprocess.Popen(base.wrap_dbus([str(base.APP)]), env=dict(self.env, **changes), stdout=log, stderr=log)
            try:
                base.wait_for_runtime_ready(self.socket, process, timeout=20)
                with base.UnixJsonClient(str(self.socket), timeout=20) as client:
                    session = base.Session(self, client)
                    session.ask("hello", client_id="listener", actor_id="listener", access_tier="admin")
                    yield session
                    session.ask("runtime-shutdown")
                self.assertEqual(process.wait(timeout=20), 0)
            finally:
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=10)

    def test_a_search_that_finds_damage_withdraws_the_claim(self):
        with self.runtime(LD_PRELOAD=str(NO_WATCHES)) as page:
            page.ask("recovery-folder-set", path=str(self.archive))
            status = lambda: page.ask("checkpoints-list")["recovery_status"]
            until(lambda: status()["current"], "the first copy")
            segment, = self.archive.rglob("*.mlb")
            segment.rename(self.trial / "lost.mlb")
            found = page.ask("checkpoints-list")
            self.assertEqual(found["checkpoints"], [])
            self.assertFalse(found["recovery_status"]["current"], found)
            self.assertIn("damaged, missing or changed", found["recovery_status"]["error"])
            until(lambda: status()["failures"] == 1, "the attempt to copy again")
            # Looking again does not start another attempt before its time.
            for _ in range(3):
                self.assertFalse(status()["busy"])
            self.assertEqual(status()["failures"], 1)
            self.assertIn("damaged, missing or changed", status()["error"])


if __name__ == "__main__":
    unittest.main()

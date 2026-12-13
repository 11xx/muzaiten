"""Deterministic controls for timing attribution, order and tail retention."""
import csv
import json
import subprocess
import tempfile
import sys
import unittest
from pathlib import Path

CASES = {"same": 0, "delay": 0, "diagnostics": 32, "autopsy": 15}


def fixture():
    rows = []
    stamp = 0
    for r in range(4):
        for name in reversed(CASES) if r & 1 else CASES:
            flags = CASES[name]
            i = list(CASES).index(name)
            for order in range(2):
                arm = "B" if order ^ ((r + i) & 1) else "A"
                mode = flags if arm == "B" else 0
                for j in range(57):
                    delay = 200000 if name == "delay" and arm == "B" else 0
                    rows.append(dict(case=name, round=r, order=order, index=j, arm=arm,
                                     phase="first" if not j else "warmup" if j <= 8 else "steady",
                                     start_ns=stamp, build_ns=10, injected_ns=delay, draw_ns=100 if j else 999999,
                                     finish_ns=7777 if j == 56 else 100, gpu_ns=32 * (j % 5 + 1),
                                     flags=mode, placements=30 if mode else 0, plan_reuse=int(not mode), glyphs=960))
                    stamp += 2000000
    return rows


def write_table(path, rows, fields):
    with path.open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=fields, delimiter="\t")
        writer.writeheader()
        writer.writerows(rows)


class Calibration(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.directory = Path(temp.name)
        self.rows = fixture()
        self.dispatches = [dict(count=c, block=b, index=i, gpu_ns=1056 if not i else 1024 * (i + 1))
                           for c in (1, 32) for b in range(4) for i in range(64)]
        device = "device=test driver=fake"
        (self.directory / "device.txt").write_text(device + " frames_in_flight=1")
        stats = dict.fromkeys(("min_ns", "p50_ns", "p95_ns", "p99_ns", "max_ns"), 20)
        scene = {"cpu": stats, "gpu": stats}
        self.run_data = dict(format="umber-autopsy/2", width=960, height=540, frame_count=1,
                             backend=device + " frames_in_flight=2", rounds=4, warmup=2, seed=7,
                             gpu_available=True, gpu_samples=4, clock={"available": False},
                             full=scene, floor=scene, profile="vk13/full")
        self.matrix = dict(format="umber-autopsy-compare/2",
                           runs=[dict(self.run_data), dict(self.run_data, profile="vk11/full")],
                           diffs=[dict(base_profile="vk13/full", candidate_profile="vk11/full")])

    def receipt(self, rows=None, dispatches=None, reject=False, noisy=False):
        path = self.directory
        write_table(path / "frames.tsv", self.rows if rows is None else rows, self.rows[0])
        write_table(path / "compute.tsv", self.dispatches if dispatches is None else dispatches, self.dispatches[0])
        (path / "autopsy.json").write_text(json.dumps(self.run_data))
        (path / "compare.json").write_text(json.dumps(self.matrix))
        p = subprocess.run([sys.executable, "-IB", Path(__file__).with_name("report.py"), path,
                            "--compute", path / "compute.tsv", "--skip-blocks", "1"],
                           capture_output=True, text=True, timeout=3)
        if noisy:
            self.assertNotEqual(p.returncode, 0)
            self.assertIn("Host delay was not distinguishable", p.stderr)
            self.assertFalse(json.loads(p.stdout)["host_delay_resolved"])
            return
        if reject:
            self.assertNotEqual(p.returncode, 0)
            self.assertIn("ValueError:", p.stderr)
            self.assertEqual(p.stdout, "")
            return
        self.assertEqual(p.returncode, 0, p.stderr)
        return json.loads(p.stdout)

    def test_phase_and_clock_boundaries(self):
        result = self.receipt()
        self.assertTrue(result["host_delay_resolved"])
        self.assertEqual(result["cases"]["delay"]["paired_delta_ns"]["work_ns"]["median"], 200000)
        a = result["cases"]["same"]["arms"]["A"]
        self.assertEqual(a["whole_plan_hits"], 192)
        self.assertEqual(a["steady"]["work_ns"], dict(n=192, median=210, p95=210, p99=7887, max=7887))
        self.assertEqual(a["gpu_observed_divisor_ns"], 32)
        self.assertEqual(result["first_draw"]["draw_ns"], 999999)
        self.assertEqual(result["cases"]["diagnostics"]["arms"]["B"]["whole_plan_hits"], 0)
        self.assertEqual(result["autopsy"]["clocks_available"], [False]*3)
        pooled = result["compute"]["pooled"]
        self.assertEqual(pooled["following"]["observed_divisor_ns"], 1024)
        self.assertEqual(pooled["first"]["n"], 6)
        self.assertEqual(pooled["following"]["n"], 378)

    def test_corrupt_blocks(self):
        rows = self.rows
        for key, value in [("arm", "B"), ("phase", "warmup"), ("start_ns", 0), ("index", 8),
                           ("plan_reuse", 0), ("placements", 30), ("flags", 32), ("gpu_ns", 0),
                           ("glyphs", 959), ("draw_ns", -1)]:
            with self.subTest(key=key):
                self.receipt(rows[:9]+[dict(rows[9], **{key: value})]+rows[10:], reject=True)
        self.receipt(rows[:-1], reject=True)
        self.receipt([dict(row, case="diagnostics") for row in rows[:57]]+rows[57:], reject=True)

    def test_indistinguishable(self):
        for row in self.rows:
            if row["case"] == "same" and row["arm"] == "B":
                row["finish_ns"] += 300000
        self.receipt(noisy=True)

    def test_compute(self):
        rows = self.dispatches
        for invalid in [[], rows[:-1], rows+rows[:1], rows[:128]+rows[192:]]:
            self.receipt(dispatches=invalid, reject=True)

    def test_reports(self):
        for field, value in [("gpu_samples", 3), ("backend", "device=other driver=fake")]:
            with self.subTest(field=field):
                self.matrix["runs"][1][field] = value
                self.receipt(reject=True)
                self.matrix["runs"][1][field] = self.run_data[field]
        self.run_data["profile"] = "vk11/full"
        self.receipt(reject=True)


if __name__ == "__main__":
    unittest.main()

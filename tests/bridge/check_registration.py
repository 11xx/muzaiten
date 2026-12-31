"""Verify that CTest launches bridge checks with separate CLI and desktop hosts."""

import json
import os
import subprocess
import sys
from pathlib import Path


def main():
    ctest = sys.argv[1]
    build = Path(sys.argv[2]).resolve(strict=True)
    cli = Path(os.path.abspath(sys.argv[3]))
    runtime = Path(os.path.abspath(sys.argv[4]))
    result = subprocess.run([ctest, "--test-dir", str(build), "--show-only=json-v1"],
                            check=True, capture_output=True, text=True, timeout=10)
    catalogue = {test["name"]: test.get("command", []) for test in json.loads(result.stdout)["tests"]}
    scripts = {
        "test_legacy_source": "check_source.py",
        "test_legacy_settled": "check_settled.py",
        "test_legacy_album_ratings": "check_album_ratings.py",
        "test_legacy_migration_e2e": "check_migration_e2e.py",
        **{f"test_legacy_return_{part}": "check_return.py" for part in ("Edits", "Exchange", "Delivery", "RoundTrip")},
    }
    for name, script in scripts.items():
        command = catalogue.get(name, [])
        if (len(command) < 6 or command[1] != "-IB" or Path(command[2]).name != script
                or Path(os.path.abspath(command[3])) != cli
                or Path(os.path.abspath(command[4])) != runtime):
            raise SystemExit(f"{name}: CTest must pass the CLI and runtime to {script}")
    print(f"Verified CLI and runtime launch arguments for {len(scripts)} bridge checks")


if __name__ == "__main__":
    main()

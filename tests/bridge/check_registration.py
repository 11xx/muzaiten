"""Verify that CTest launches bridge checks with separate CLI and desktop hosts."""

import json
import subprocess
import sys
from pathlib import Path


def main():
    ctest = sys.argv[1]
    build = Path(sys.argv[2]).resolve(strict=True)
    cli = Path(sys.argv[3]).resolve(strict=True)
    desktop = Path(sys.argv[4]).resolve(strict=True)
    result = subprocess.run([ctest, "--test-dir", str(build), "--show-only=json-v1"],
                            check=True, capture_output=True, text=True, timeout=10)
    catalogue = {test["name"]: test.get("command", []) for test in json.loads(result.stdout)["tests"]}
    scripts = {
        "test_legacy_source": "check_source.py",
        "test_legacy_preparation": "check_prepare.py",
        "test_legacy_delivery": "check_delivery.py",
        "test_migrated_playback": "check_migrated_playback.py",
        "test_history_wal_startup": "check_history_startup.py",
    }
    for name, script in scripts.items():
        command = catalogue.get(name, [])
        if (len(command) < 6 or command[1] != "-IB" or Path(command[2]).name != script
                or Path(command[3]).resolve() != cli or Path(command[4]).resolve() != desktop):
            raise SystemExit(f"{name}: CTest must pass the CLI and desktop to {script}")
    print(f"Verified CLI and desktop launch arguments for {len(scripts)} bridge checks")


if __name__ == "__main__":
    main()

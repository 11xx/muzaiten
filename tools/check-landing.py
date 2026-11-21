"""Run the prepared native witnesses serially and report the cost of each check."""

from pathlib import Path
import re
import subprocess
import sys
import time


def main():
    build = Path(sys.argv[1]).resolve(strict=True)
    rows = (build / "landing-witnesses.tsv").read_text().splitlines()
    if not rows:
        sys.exit("No landing witnesses configured")
    with (build / "landing-timings.tsv").open("w") as timings:
        print("arc-check-timings/1", file=timings)
        for line in rows:
            name, *args = line.split("\t")
            start = time.monotonic()
            result = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            elapsed = round(1000 * (time.monotonic() - start))
            skipped = re.search(rb"^SKIP\s*:|^OK \(skipped=", result.stdout, re.MULTILINE)
            passed = result.returncode == 0 and not skipped
            print(name, elapsed, "pass" if passed else "fail", sep="\t", file=timings, flush=True)
            print(f"{name} {elapsed} ms", flush=True)
            if not passed:
                sys.stderr.buffer.write(result.stdout)
                sys.exit(f"{name} failed or skipped (exit {result.returncode})")


if __name__ == "__main__":
    main()

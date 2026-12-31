"""A module under src/ uses only the modules before it in ORDER, apart from the exceptions counted below.

An exception may shrink but not grow. When an include against the order goes away, lower its number here.
Run with --list to see every include that goes against the order.
"""
from collections import defaultdict
from pathlib import Path
import re
import sys

ORDER = """native mpd fs core db features musicdata playback player domain scanner artwork reco search ipc mpris
           projections extensions scrobble authority app playlist bridge indexer runtime cli""".split()
SEPARATE = {"umber"}  # The desktop is a program of its own and reaches the runtime through its socket.

EXCEPTIONS = {
    ("app", "runtime"): 17,
    ("db", "app"): 2, ("db", "scanner"): 2, ("db", "search"): 3,
    ("domain", "app"): 10, ("domain", "projections"): 2, ("domain", "scanner"): 4,
    ("extensions", "app"): 1,
    ("features", "app"): 3, ("features", "domain"): 1, ("features", "projections"): 1,
    ("features", "reco"): 1,
    ("mpd", "app"): 1, ("mpd", "db"): 1,
    ("playback", "indexer"): 1,
    ("player", "extensions"): 2,
    ("projections", "app"): 2, ("projections", "runtime"): 3,
    ("reco", "app"): 4, ("reco", "projections"): 3, ("reco", "runtime"): 1,
    ("scanner", "app"): 3,
    ("scrobble", "app"): 6,
    ("search", "app"): 3, ("search", "projections"): 2, ("search", "runtime"): 3,
}

source = Path(__file__).resolve().parents[1] / "src"
place = {module: i for i, module in enumerate(ORDER)}
against = defaultdict(set)
problems = []
for path in sorted(source.rglob("*")):
    if path.suffix not in {".h", ".cpp", ".c", ".inc", ".in"}:
        continue
    module = path.relative_to(source).parts[0]
    if module not in place and module not in SEPARATE:
        problems.append(f"src/{module} has no place in ORDER")
        continue
    for used, header in re.findall(r'^\s*#\s*include\s+["<]([a-z0-9]+)/([^">]+)[">]', path.read_text(), re.M):
        if used == module or not (source / used / header).is_file():
            continue
        if module in SEPARATE or used in SEPARATE:
            problems.append(f"{path.relative_to(source.parent)} includes {used}/{header}, but {', '.join(SEPARATE)} stands apart")
        elif place.get(used, -1) > place[module]:
            against[module, used].add(f"{path.relative_to(source.parent)} includes {used}/{header}")

if "--list" in sys.argv:
    print("\n".join(line for pair in sorted(against) for line in sorted(against[pair])))
for pair in sorted(against.keys() | EXCEPTIONS.keys()):
    found, allowed = len(against[pair]), EXCEPTIONS.get(pair, 0)
    if found > allowed:
        problems += [f"{pair[0]} comes before {pair[1]}: {allowed} exceptions allowed, {found} found",
                     *(f"    {line}" for line in sorted(against[pair]))]
    elif found < allowed:
        problems.append(f"Good: {pair[0]} needs {pair[1]} in {found} places now. Lower {pair} from {allowed} to {found}")
if problems:
    sys.exit("\n".join(dict.fromkeys(problems)))
print(f"PASS {sum(EXCEPTIONS.values())} includes against the order, none new")

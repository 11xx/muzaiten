"""Every command that the runtime handles has one entry in the command table, and nothing else has.

An unlisted command would still run, but only for administrative clients, and it would announce
itself as a playback change.
"""
from pathlib import Path
import re
import sys

root = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[1]
handlers = [root / "src/app/AppCore_Ipc.cpp", root / "src/ipc/IpcServer.cpp",
            *sorted((root / "src/runtime").glob("RuntimeIpcV2*.cpp")),
            root / "src/extensions/ExtensionHost.cpp"]
handled = {}
for source in handlers:
    for name in re.findall(r'\bcommand == (?:std::string\()?"([a-z0-9-]+)"', source.read_text()):
        handled.setdefault(name, source.name)

policy = (root / "src/ipc/IpcPolicy.cpp").read_text()
table = re.search(r"kRuntimeCommands\[\] = \{\n(.*?)\n\};", policy, re.S)
assert table, "The command table is not where this check looks for it"
listed = set(re.findall(r'^    \{"([a-z0-9-]+)", ', table[1], re.M))
assert len(listed) == len(table[1].splitlines()), "Give each command one line in the table"

missing = sorted(handled.keys() - listed)
unused = sorted(listed - handled.keys())
if missing or unused:
    sys.exit("\n".join([f"{name} is handled in {handled[name]} but has no entry in the command table" for name in missing]
                       + [f"{name} is in the command table but nothing handles it" for name in unused]))
print(f"PASS {len(listed)} runtime commands have one entry each")

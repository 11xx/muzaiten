"""Verify the input corpus and the separate application profile without extracting either."""

from hashlib import sha256
import json
from pathlib import Path, PurePosixPath
import sys
import tarfile


def manifest(digests):
    return "".join(f"{digest}  {name}\n" for name, digest in sorted(digests.items())).encode()


def check(archive, pin, profile_pin):
    revision, generation, draft, corpus = pin.read_text().splitlines()
    profile = json.loads(profile_pin.read_bytes())
    if generation != "MDM 1" or draft != "MZT 1 draft 4":
        raise ValueError("unsupported contract pin")
    profile_dir = PurePosixPath("profiles", profile["name"])
    core_hashes = {}
    profile_hashes = {}
    retained = {}
    keep = {"vectors/MANIFEST", "vectors/CORPUS", str(profile_dir / "profile.json")}
    seen = set()
    with tarfile.open(archive, "r|gz") as source:
        if revision != "music-data " + source.pax_headers.get("comment", ""):
            raise ValueError("archive revision differs from the pin")
        for member in source:
            if member.isdir():
                continue
            name = member.name
            if not member.isfile() or name in seen:
                raise ValueError(f"unexpected archive member {name}")
            seen.add(name)
            data = source.extractfile(member).read()
            path = PurePosixPath(name)
            if name in keep:
                retained[name] = data
            if name.startswith(("vectors/", "conformance/")) or name in {
                "third_party/typeid/valid.yml", "third_party/typeid/invalid.yml"
            }:
                if path.name != "README.md" and name not in keep:
                    core_hashes[name] = sha256(data).hexdigest()
            if path.parent == profile_dir and path.suffix in {".json", ".cddl", ".sql"}:
                profile_hashes[path.name] = sha256(data).hexdigest()
    core = manifest(core_hashes)
    if core != retained["vectors/MANIFEST"]:
        raise ValueError("core manifest differs from the archived inputs")
    digest = sha256(core).hexdigest()
    if corpus != f"corpus {digest}" or retained["vectors/CORPUS"] != f"{digest}\n".encode():
        raise ValueError("core corpus digest differs from the pin")
    descriptor = json.loads(retained[str(profile_dir / "profile.json")])
    if profile != {
        "name": descriptor["name"],
        "version": descriptor["version"],
        "sha256": sha256(manifest(profile_hashes)).hexdigest(),
    }:
        raise ValueError("application profile differs from its pin")
    print(f"{len(core_hashes)} core inputs, {len(profile_hashes)} application profile sources")


if __name__ == "__main__":
    check(*(Path(arg) for arg in sys.argv[1:]))

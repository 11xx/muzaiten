"""Verify the input corpus, archive digest, generated includes, and application profile."""

from hashlib import sha256
import json
from pathlib import Path, PurePosixPath
import subprocess
import sys
import tarfile
import tempfile


def manifest(digests):
    return "".join(f"{digest}  {name}\n" for name, digest in sorted(digests.items())).encode()


def check(archive, pin, profile_pin, schema_script=None, shapes_inc=None, semantics_inc=None):
    lines = pin.read_text().splitlines()
    if len(lines) != 5:
        raise ValueError("contract pin must declare revision, generation, draft, corpus, and archive digest")
    revision, generation, draft, corpus, archive_pin = lines
    profile = json.loads(profile_pin.read_bytes())
    if generation != "MDM 1" or draft != "MZT 1 draft 5":
        raise ValueError("unsupported contract pin")
    actual_archive_digest = sha256(archive.read_bytes()).hexdigest()
    if archive_pin != f"archive {actual_archive_digest}":
        raise ValueError("contract archive digest differs from the pin")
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
    if schema_script is not None or shapes_inc is not None or semantics_inc is not None:
        if schema_script is None or shapes_inc is None or semantics_inc is None:
            raise ValueError("schema script and both generated includes must be supplied together")
        with tempfile.TemporaryDirectory() as tmpdir:
            gen_shapes = Path(tmpdir) / "Shapes.inc"
            gen_semantics = Path(tmpdir) / "Semantics.inc"
            subprocess.run(
                [sys.executable, "-I", str(schema_script), str(archive), str(gen_shapes), str(gen_semantics)],
                check=True,
            )
            if gen_shapes.read_bytes() != shapes_inc.read_bytes():
                raise ValueError("generated Shapes.inc differs from the contract archive")
            if gen_semantics.read_bytes() != semantics_inc.read_bytes():
                raise ValueError("generated Semantics.inc differs from the contract archive")
    print(f"{len(core_hashes)} core inputs, {len(profile_hashes)} application profile sources")


if __name__ == "__main__":
    args = [Path(arg) for arg in sys.argv[1:]]
    if len(args) not in (3, 6):
        raise SystemExit(
            "usage: check_contract.py ARCHIVE PIN PROFILE_PIN [SCHEMA_SCRIPT SHAPES_INC SEMANTICS_INC]"
        )
    check(*args)

"""Verify check_contract.py rejects content drift in registry/services.json."""

from hashlib import sha256
import io
import json
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile


def mutate_qobuz_album_pattern(source_archive: Path, dest_archive: Path) -> None:
    with tarfile.open(source_archive, "r:gz") as src:
        pax_headers = dict(src.pax_headers)
        with tarfile.open(dest_archive, "w:gz", format=tarfile.PAX_FORMAT, pax_headers=pax_headers) as dst:
            mutated = False
            for member in src.getmembers():
                if member.isfile():
                    raw = src.extractfile(member).read()
                    if member.name == "registry/services.json":
                        reg = json.loads(raw)
                        assert reg["qobuz"]["items"]["album"]["key"] == "[0-9a-z]+"
                        reg["qobuz"]["items"]["album"]["key"] = "[0-9]+"
                        raw = (json.dumps(reg, indent=2) + "\n").encode("utf-8")
                        mutated = True
                    info = tarfile.TarInfo(member.name)
                    info.size = len(raw)
                    info.mode = member.mode
                    info.mtime = member.mtime
                    info.type = member.type
                    dst.addfile(info, io.BytesIO(raw))
                else:
                    dst.addfile(member)
            if not mutated:
                raise RuntimeError("registry/services.json missing from contract archive")


def main() -> None:
    check_script, archive, pin, profile_pin, schema_script, shapes_inc, semantics_inc = (
        Path(arg) for arg in sys.argv[1:]
    )
    with tempfile.TemporaryDirectory() as tmpdir:
        tmp = Path(tmpdir)
        mutated_archive = tmp / "contract-drifted.tar.gz"
        mutate_qobuz_album_pattern(archive, mutated_archive)

        # 1. Keeping the pinned revision marker and pin file must fail on the archive digest check.
        res_pin = subprocess.run(
            [sys.executable, "-I", str(check_script), str(mutated_archive), str(pin), str(profile_pin)],
            capture_output=True,
            text=True,
        )
        if res_pin.returncode == 0:
            raise AssertionError("check_contract.py accepted a mutated registry/services.json archive")
        if "contract archive digest differs from the pin" not in res_pin.stderr:
            raise AssertionError(f"unexpected failure output for archive digest check:\n{res_pin.stderr}")

        # 2. Even if the archive SHA-256 line were updated to match the mutated archive,
        # regenerating Semantics.inc from the archive must still reject byte drift against the built include.
        pin_lines = pin.read_text().splitlines()
        mutated_digest = sha256(mutated_archive.read_bytes()).hexdigest()
        mutated_pin = tmp / "music-data.pin"
        mutated_pin.write_text("\n".join(pin_lines[:-1] + [f"archive {mutated_digest}"]) + "\n")

        res_inc = subprocess.run(
            [
                sys.executable,
                "-I",
                str(check_script),
                str(mutated_archive),
                str(mutated_pin),
                str(profile_pin),
                str(schema_script),
                str(shapes_inc),
                str(semantics_inc),
            ],
            capture_output=True,
            text=True,
        )
        if res_inc.returncode == 0:
            raise AssertionError("check_contract.py accepted regenerated Semantics.inc drift")
        if "generated Semantics.inc differs from the contract archive" not in res_inc.stderr:
            raise AssertionError(f"unexpected failure output for include comparison:\n{res_inc.stderr}")

    print("contract pin drift negative control passed")


if __name__ == "__main__":
    main()

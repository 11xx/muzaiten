"""Verify provenance and SHA-256 integrity of vendored third_party Umber stack."""
import hashlib
from pathlib import Path
import re
import sys
import unittest

ROOT = Path(sys.argv.pop(1)).resolve() if len(sys.argv) > 1 else Path(__file__).resolve().parent.parent

COMPONENTS = (
    ("gishur", r"\d+\.\d+\.\d+"),
    ("umber", r"\d+\.\d+\.\d+\.\d+"),
    ("umber-shell", r"\d+\.\d+\.\d+"),
)


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(65536), b""):
            digest.update(chunk)
    return digest.hexdigest()


class VendoredStackIntegrityTest(unittest.TestCase):
    def test_provenance_and_checksums(self):
        for name, version_pattern in COMPONENTS:
            with self.subTest(component=name):
                comp_dir = ROOT / "third_party" / name
                self.assertTrue(comp_dir.is_dir(), f"Missing vendored directory: {comp_dir}")

                version_path = comp_dir / "VERSION"
                source_path = comp_dir / "SOURCE"
                sums_path = comp_dir / "SHA256SUMS"
                for required in (version_path, source_path, sums_path):
                    self.assertTrue(required.is_file(), f"Missing {required}")

                version = version_path.read_text(encoding="utf-8").strip()
                self.assertRegex(version, rf"^{version_pattern}$")

                source_lines = source_path.read_text(encoding="utf-8").splitlines()
                self.assertGreaterEqual(len(source_lines), 2, f"Malformed SOURCE in {comp_dir}")
                self.assertRegex(
                    source_lines[0],
                    rf"^{re.escape(name)} {re.escape(version)}, ref \S+, commit [0-9a-f]{{40}}, unmodified\.$",
                )

                recorded = {}
                for lineno, line in enumerate(sums_path.read_text(encoding="utf-8").splitlines(), 1):
                    match = re.fullmatch(r"([0-9a-f]{64})  \./(.+)", line)
                    self.assertIsNotNone(match, f"Malformed SHA256SUMS line {lineno} in {sums_path}: {line!r}")
                    digest, rel = match.group(1), match.group(2)
                    self.assertNotIn(rel, recorded, f"Duplicate SHA256SUMS entry {rel} in {sums_path}")
                    target = (comp_dir / rel).resolve()
                    self.assertTrue(target.is_relative_to(comp_dir.resolve()), f"Escaping path {rel}")
                    self.assertTrue(target.is_file(), f"Missing vendored file listed in SHA256SUMS: {target}")
                    actual = sha256_file(target)
                    self.assertEqual(actual, digest, f"Checksum drift in {comp_dir / rel}")
                    recorded[rel] = digest

                on_disk = {
                    p.relative_to(comp_dir).as_posix()
                    for p in comp_dir.rglob("*")
                    if p.is_file() and p.name != "SHA256SUMS"
                }
                self.assertEqual(
                    on_disk,
                    set(recorded.keys()),
                    f"Vendored tree inventory mismatch in {comp_dir}",
                )


if __name__ == "__main__":
    unittest.main()

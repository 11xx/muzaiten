#!/usr/bin/env python3
"""The Han data notice, its licence copies and the package metadata agree."""
import os
import pathlib
import re
import subprocess
import tempfile
import unittest
import xml.etree.ElementTree as ET

ROOT = pathlib.Path(__file__).resolve().parents[1]
HAN = ROOT / "third_party/libfold/data/tables/han"

# Package component licenses of published releases, keyed by version. muzaiten-bin
# downloads one of these artifacts rather than building the current source.
RELEASED_COMPONENT_LICENSES = {"2026.9.11": {"Unlicense"}}


def files_under(root):
    return {p.relative_to(root).as_posix(): p.read_bytes() for p in root.rglob("*") if p.is_file()}


class HanNoticeTests(unittest.TestCase):
    def setUp(self):
        self.notice = (HAN / "NOTICE").read_text(encoding="utf-8")

    def test_notice_names_every_licence_copy(self):
        named = set(re.findall(r"licenses/[\w.-]+\.txt", self.notice))
        self.assertTrue(named)
        self.assertEqual(named, {name for name in files_under(HAN) if name.startswith("licenses/")})

    def test_unicode_data_licence_is_the_installed_copy(self):
        # Normalization and character classes use Unicode data in every profile.
        self.assertEqual((ROOT / "third_party/libfold/data/unihan/UNICODE-LICENSE.txt").read_bytes(),
                         (HAN / "licenses/UNICODE-3.0.txt").read_bytes())

    def test_package_metadata_matches_the_notice(self):
        licenses = {"Unlicense"} | set(re.findall(r"^  License: (\S+)\.$", self.notice, re.M))
        self.assertGreater(len(licenses), 1)
        for name in ("muzaiten-bin", "muzaiten-git"):
            text = (ROOT / "packaging/aur" / name / ".SRCINFO").read_text()
            declared = {line.split("=", 1)[1].strip() for line in text.splitlines() if line.strip().startswith("license =")}
            build = (ROOT / "packaging/aur" / name / "PKGBUILD").read_text()
            expected = licenses
            if name == "muzaiten-bin":
                # The binary recipe repackages a published artifact, so it declares the
                # components of that release; a new release ships the current inventory.
                version = re.search(r"^pkgver=(\S+)$", build, re.M).group(1)
                expected = RELEASED_COMPONENT_LICENSES.get(version, licenses)
            self.assertEqual(declared, expected, name)
            build_licenses = set(re.search(r"^license=\(([^)]*)\)$", build, re.M).group(1).replace("'", "").split())
            self.assertEqual(build_licenses, expected, name)
        expression = ET.parse(ROOT / "packaging/org.11xx.muzaiten.metainfo.xml").getroot().findtext("project_license")
        self.assertEqual(set(expression.split(" AND ")), licenses)
        for license in licenses:
            self.assertIn("'" + license + "'", (ROOT / "packaging/build-release.sh").read_text())

    def test_staged_install_carries_notice_and_exact_licences(self):
        scratch = pathlib.Path(os.environ.get("TMPDIR", ROOT / "build"))
        scratch.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="han-notices-", dir=scratch) as directory:
            root = pathlib.Path(directory)
            source, build, stage = root / "source", root / "build", root / "stage"
            source.mkdir()
            (source / "CMakeLists.txt").write_text(f'''cmake_minimum_required(VERSION 3.20)
project(HanNoticeInstall NONE)
include(GNUInstallDirs)
include("{ROOT.as_posix()}/cmake/HanNotices.cmake")
muzaiten_install_han_notices("{ROOT.as_posix()}")
''')
            for command in (["cmake", "-S", str(source), "-B", str(build)],
                            ["cmake", "--install", str(build), "--prefix", str(stage), "--component", "HanNotices"]):
                result = subprocess.run(command, capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(files_under(stage / "share/licenses/muzaiten"),
                             {"UNLICENSE": (ROOT / "UNLICENSE").read_bytes(), **files_under(HAN)})


if __name__ == "__main__":
    unittest.main()

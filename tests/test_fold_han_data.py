#!/usr/bin/env python3
"""Exercise Han fold generation and authored-data checks without a network."""

from __future__ import annotations

import contextlib
import hashlib
import importlib.util
import io
import json
import pathlib
import sys
import tempfile
import unittest
import zipfile
from unittest import mock


ROOT = pathlib.Path(sys.argv.pop(1)).resolve()


def load_tool(name: str, path: pathlib.Path):
    spec = importlib.util.spec_from_file_location(name, path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"could not load {path}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


foldgen = load_tool("foldgen", ROOT / "tools" / "foldgen.py")
checker = load_tool("fold_han_data", ROOT / "tools" / "fold-han-data.py")


class FoldHanDataTests(unittest.TestCase):
    def setUp(self):
        self.cns_archive_patch = mock.patch.object(checker, "cns_archives", return_value=(pathlib.Path("properties"), pathlib.Path("mappings")))
        self.cns_readings_patch = mock.patch.object(checker, "cns_readings", return_value={})
        self.cns_archive_patch.start()
        self.cns_readings_patch.start()
        self.addCleanup(self.cns_archive_patch.stop)
        self.addCleanup(self.cns_readings_patch.stop)

    def test_unihan_pin_accepts_runtime_mismatch_and_rejects_bad_hash(self):
        with tempfile.TemporaryDirectory() as directory:
            cache = pathlib.Path(directory)
            archive = cache / f"Unihan-{checker.UNIHAN_VERSION}.zip"
            archive.write_bytes(b"verified reference")
            digest = hashlib.sha256(archive.read_bytes()).hexdigest()
            with mock.patch.object(checker, "TOOLS_CACHE", cache), \
                 mock.patch.object(checker, "UNIHAN_SHA256", digest):
                for version in ("15.0.0", "16.0.0", "17.0.0"):
                    with self.subTest(runtime=version), \
                         mock.patch.object(checker.unicodedata, "unidata_version", version):
                        self.assertEqual(checker.unihan_archive(archive), archive)
                        self.assertEqual(checker.unihan_archive(None), archive)
                archive.write_bytes(b"corrupt reference")
                for path in (archive, None):
                    with self.subTest(path=path), \
                         self.assertRaisesRegex(SystemExit, "expected Unihan 18.0.0"):
                        checker.unihan_archive(path)

    def test_generation_filters_runtime_categories_and_repeats_bytes(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            archive = root / "Unihan.zip"
            with zipfile.ZipFile(archive, "w") as zipped:
                zipped.writestr("Unihan_Readings.txt", (
                    "U+3404\tkMandarin\tqī\n"
                    "U+3403\tkMandarin\thē\n"
                    "U+3402\tkMandarin\txǐ\n"
                    "U+3402\tkHanyuPinyin\t10001.010:yǐ\n"
                    "U+3401\tkHanyuPinyin\t10001.020:tiàn,xīn\n"
                    "U+3400\tkMandarin\tqiū\n"
                    "U+323B0\tkMandarin\thē\n"
                    "U+0041\tkMandarin\tqiū\n"
                ))
                zipped.writestr("Unihan_Variants.txt", (
                    "U+3400\tkSimplifiedVariant\tU+4E00\n"
                    "U+3401\tkSimplifiedVariant\tU+4E00\n"
                    "U+3402\tkSimplifiedVariant\tU+3402 U+4E00\n"
                    "U+3403\tkSimplifiedVariant\tU+4E00\n"
                    "U+3404\tkSimplifiedVariant\tU+4E00\n"
                    "U+323B0\tkSimplifiedVariant\tU+4E00\n"
                    "U+0041\tkSimplifiedVariant\tU+4E00\n"
                ))
            authored = root / "authored"
            authored.mkdir()
            (authored / "han.tsv").write_text("㐀\tqiū\t一\n", encoding="utf-8")
            categories = {"㐀": "Lo", "㐁": "Lo", "㐂": "Lo", "㐃": "Cn", "㐄": "Mn", "一": "Lo", "\U000323b0": "Cn", "A": "Lo"}
            output = root / "output"
            with mock.patch.object(checker, "UNIHAN_SHA256", hashlib.sha256(archive.read_bytes()).hexdigest()), \
                 mock.patch.object(checker, "IDEOGRAPH_BLOCKS", [(0x3400, 0x3404), (0x4E00, 0x4E00), (0x323B0, 0x323B0)]), \
                 mock.patch.object(checker.unicodedata, "category", side_effect=categories.__getitem__):
                for ch in ("㐃", "㐄", "\U000323b0", "A"):
                    self.assertFalse(checker.is_unihan_ideograph(ch))
                with mock.patch.object(checker.unicodedata, "unidata_version", "16.0.0"):
                    with self.assertRaisesRegex(SystemExit, r"Unihan 18\.0\.0.*3 ideograph key\(s\).*16\.0\.0"):
                        checker.generate(archive, authored, output)
                    self.assertFalse(output.exists())
                    with contextlib.redirect_stderr(warn := io.StringIO()):
                        checker.generate(archive, authored, output, allow_dropped=True)
                    self.assertIn("3 ideograph key(s)", warn.getvalue())
                first = {p.name: p.read_bytes() for p in output.glob("*.tsv")}
                header = (
                    "# Generated by tools/fold-han-data.py from Unihan 18.0.0.\n"
                    f"# Source: {checker.UNIHAN_URL}\n"
                    f"# SHA-256: {checker.UNIHAN_SHA256}\n"
                    "# Python Unicode data: 16.0.0.\n"
                    "# Unicode License v3: see UNICODE-LICENSE.txt.\n"
                    + "# references: " + json.dumps({"unihan": {
                        "source": checker.UNIHAN_URL,
                        "revision": checker.UNIHAN_VERSION,
                        "sha256": checker.UNIHAN_SHA256,
                    }}, sort_keys=True, separators=(",", ":")) + "\n"
                )
                self.assertEqual(first, {
                    "han_pinyin.tsv": (header + "# toneless pinyin<TAB>ideographs with that default reading\n"
                                       "tian\t㐁\nxi\t㐂\n").encode("utf-8"),
                    "han_simplified.tsv": (header + "# simplified<TAB>ideographs folded onto it\n"
                                           "一\t㐁\n").encode("utf-8"),
                })
                pinyin = (output / "han_pinyin.tsv").read_text(encoding="utf-8")
                simplified = (output / "han_simplified.tsv").read_text(encoding="utf-8")
                pinyin_rows = [line for line in pinyin.splitlines() if not line.startswith("#")]
                self.assertEqual(pinyin_rows, ["tian\t㐁", "xi\t㐂"])
                self.assertEqual([line for line in simplified.splitlines() if not line.startswith("#")],
                                 ["一\t㐁"])
                for text in (pinyin, simplified):
                    self.assertIn("from Unihan 18.0.0.", text)
                    self.assertIn("# Python Unicode data: 16.0.0.", text)
                    self.assertIn(f"# SHA-256: {checker.UNIHAN_SHA256}", text)
                    self.assertIn(f"# Source: {checker.UNIHAN_URL}", text)
                with mock.patch.object(checker.unicodedata, "unidata_version", "17.0.0"):
                    with contextlib.redirect_stderr(io.StringIO()):
                        checker.generate(archive, authored, output, allow_dropped=True)
                    self.assertEqual(pinyin_rows, [line for line in (output / "han_pinyin.tsv")
                                    .read_text(encoding="utf-8").splitlines() if not line.startswith("#")])
                    categories["㐃"] = "Lo"
                    categories["\U000323b0"] = "Lo"
                    with contextlib.redirect_stderr(io.StringIO()):
                        checker.generate(archive, authored, output, allow_dropped=True)
                self.assertIn("he\t㐃\U000323b0\n", (output / "han_pinyin.tsv").read_text(encoding="utf-8"))
                self.assertIn("一\t㐁㐃\U000323b0\n", (output / "han_simplified.tsv").read_text(encoding="utf-8"))
                self.assertIn("# Python Unicode data: 17.0.0.",
                              (output / "han_pinyin.tsv").read_text(encoding="utf-8"))

    def test_generation_withholds_unsupported_targets_without_selecting_an_alternative(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            archive = root / "Unihan.zip"
            with zipfile.ZipFile(archive, "w") as zipped:
                zipped.writestr("Unihan_Readings.txt", "".join(f"U+{cp:X}\tkMandarin\tmù\n" for cp in range(0x3400, 0x3404)))
                zipped.writestr("Unihan_Variants.txt", (
                    "U+3400\tkSimplifiedVariant\tU+331F0 U+4E00\n"
                    "U+3401\tkSimplifiedVariant\tU+3404\n"
                    "U+3402\tkSimplifiedVariant\tU+4E00\n"
                    "U+3403\tkSimplifiedVariant\tU+0041\n"))
            categories = {**{chr(cp): "Lo" for cp in range(0x3400, 0x3404)}, "㐄": "Cn", "一": "Lo"}
            with (mock.patch.object(checker, "UNIHAN_SHA256", hashlib.sha256(archive.read_bytes()).hexdigest()),
                  mock.patch.object(checker, "IDEOGRAPH_BLOCKS", [(0x3400, 0x3404), (0x4E00, 0x4E00)]),
                  mock.patch.object(checker.unicodedata, "category", side_effect=categories.__getitem__)):
                with self.assertRaisesRegex(SystemExit, "1 simplified target\\(s\\)"):
                    checker.generate(archive, root / "authored", root / "output")
                with contextlib.redirect_stderr(warn := io.StringIO()):
                    checker.generate(archive, root / "authored", root / "output", allow_dropped=True)
                self.assertIn("1 simplified target(s)", warn.getvalue())
            simple = (root / "output/han_simplified.tsv").read_text()
            self.assertEqual([line for line in simple.splitlines() if not line.startswith("#")], ["一\t㐂"])
            self.assertIn("mu\t㐀㐁㐂㐃\n", (root / "output/han_pinyin.tsv").read_text())
            fields = checker.unihan_fields(archive, "kSimplifiedVariant")
            self.assertEqual(fields["kSimplifiedVariant"]["㐀"], "U+331F0 U+4E00")

    def test_generation_fails_on_older_unicode_runtime_drops_unless_allowed(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            archive = root / "Unihan.zip"
            with zipfile.ZipFile(archive, "w") as zipped:
                # U+4E00 is BMP, U+2EBF0 is Extension I (inside IDEOGRAPH_BLOCKS),
                # and U+323B0 is Extension J (outside IDEOGRAPH_BLOCKS).
                zipped.writestr("Unihan_Readings.txt", (
                    "U+4E00\tkMandarin\tyī\n"
                    "U+2EBF0\tkMandarin\thē\n"
                    "U+323B0\tkMandarin\tzhē\n"
                ))
                zipped.writestr("Unihan_Variants.txt", "U+2EBF0\tkSimplifiedVariant\tU+4E00\n")
            authored = root / "authored"
            authored.mkdir()
            output = root / "output"
            older_categories = {"一": "Lo", "\U0002ebf0": "Cn", "\U000323b0": "Cn"}
            with (mock.patch.object(checker, "UNIHAN_SHA256", hashlib.sha256(archive.read_bytes()).hexdigest()),
                  mock.patch.object(checker, "IDEOGRAPH_BLOCKS", [(0x4E00, 0x4E00), (0x2EBF0, 0x2EBF0)]),
                  mock.patch.object(checker.unicodedata, "unidata_version", "15.0.0"),
                  mock.patch.object(checker.unicodedata, "category", side_effect=older_categories.__getitem__)):
                with self.assertRaisesRegex(
                    SystemExit,
                    r"Unihan 18\.0\.0 has 1 ideograph key\(s\) in IDEOGRAPH_BLOCKS "
                    r"skipped by Python Unicode 15\.0\.0.*--allow-runtime-drops",
                ):
                    checker.main(["generate", "--unihan", str(archive), "--authored", str(authored), str(output)])
                self.assertFalse(output.exists())

                with contextlib.redirect_stderr(warn := io.StringIO()):
                    status = checker.main([
                        "generate", "--unihan", str(archive), "--authored", str(authored),
                        "--allow-runtime-drops", str(output),
                    ])
                self.assertEqual(status, 0)
                self.assertIn("1 ideograph key(s)", warn.getvalue())
                self.assertIn("15.0.0", warn.getvalue())
                self.assertIn(checker.UNIHAN_VERSION, warn.getvalue())
                self.assertIn("yi\t一\n", (output / "han_pinyin.tsv").read_text(encoding="utf-8"))

            # When all IDEOGRAPH_BLOCKS entries are Lo, out-of-range Extension J
            # entries do not trigger a runtime drop failure.
            complete_categories = {"一": "Lo", "\U0002ebf0": "Lo", "\U000323b0": "Cn"}
            clean_output = root / "clean-output"
            with (mock.patch.object(checker, "UNIHAN_SHA256", hashlib.sha256(archive.read_bytes()).hexdigest()),
                  mock.patch.object(checker, "IDEOGRAPH_BLOCKS", [(0x4E00, 0x4E00), (0x2EBF0, 0x2EBF0)]),
                  mock.patch.object(checker.unicodedata, "unidata_version", "16.0.0"),
                  mock.patch.object(checker.unicodedata, "category", side_effect=complete_categories.__getitem__),
                  contextlib.redirect_stderr(err := io.StringIO())):
                status = checker.main([
                    "generate", "--unihan", str(archive), "--authored", str(authored), str(clean_output),
                ])
            self.assertEqual(status, 0)
            self.assertEqual(err.getvalue(), "")
            self.assertIn("he\t\U0002ebf0\n", (clean_output / "han_pinyin.tsv").read_text(encoding="utf-8"))

    def test_cns_archives_parse_polyphones_and_skip_private_plane(self):
        self.cns_archive_patch.stop()
        self.cns_readings_patch.stop()
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            properties, mappings = root / "Properties.zip", root / "MapingTables.zip"
            with zipfile.ZipFile(properties, "w") as archive:
                archive.writestr("CNS_pinyin_2.txt", "ㄐㄧ\tjī\nㄑㄧ\tqī\nㄑㄧˊ\tqí\n")
                archive.writestr("CNS_phonetic.txt", "1-1111\tㄐㄧ\n1-1111\tㄑㄧ\n1-1111\tㄑㄧˊ\n15-1111\tㄐㄧ\n")
            with zipfile.ZipFile(mappings, "w") as archive:
                archive.writestr("Unicode/CNS2UNICODE_Unicode BMP.txt", "1-1111\t671F\n")
                archive.writestr("Unicode/CNS2UNICODE_Unicode 15.txt", "15-1111\tF6001\n")
            with mock.patch.object(checker, "CNS_SHA256", {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in (properties, mappings)}):
                self.assertEqual(checker.cns_archives((properties, mappings)), (properties, mappings))
                self.assertEqual(checker.cns_readings((properties, mappings)), {"期": ["jī", "qī", "qí"]})
                properties.write_bytes(b"bad")
                with self.assertRaisesRegex(ValueError, "sha256"):
                    checker.cns_archives((properties, mappings))

    def cns_fixture(self, root, pinyin, phonetic, mapping, sources=""):
        properties, mappings = root / "Properties.zip", root / "MapingTables.zip"
        with zipfile.ZipFile(properties, "w") as archive:
            archive.writestr("CNS_pinyin_2.txt", pinyin)
            archive.writestr("CNS_phonetic.txt", phonetic)
            archive.writestr("CNS_source.txt", sources)
        with zipfile.ZipFile(mappings, "w") as archive:
            archive.writestr("Unicode/CNS2UNICODE_Unicode BMP.txt", mapping)
        return properties, mappings

    def test_cns_file_order_survives_duplicate_codes_and_mapping_order(self):
        self.cns_readings_patch.stop()
        with tempfile.TemporaryDirectory() as directory:
            paths = self.cns_fixture(pathlib.Path(directory), "甲\tqī\n乙\tjī\n丙\tqí\n",
                                     "1-1112\t甲\n1-1111\t乙\n1-1112\t甲\n1-1111\t丙\n",
                                     "1-1111\t671F\n1-1112\t671F\n")
            self.assertEqual(checker.cns_readings(paths)["期"], ["qī", "jī", "qí"])

    def test_exceptional_cns_syllables_and_held_nucleusless_token(self):
        self.cns_readings_patch.stop()
        with tempfile.TemporaryDirectory() as directory:
            readings = ["piā", "yái", "nuí", "sēi", "gué", "q", "cuì"]
            paths = self.cns_fixture(pathlib.Path(directory),
                                     "".join(f"注{i}\t{r}\n" for i, r in enumerate(readings)),
                                     "".join(f"1-1111\t注{i}\n" for i in range(len(readings))),
                                     "1-1111\t671F\n")
            result = checker.cns_readings(paths)
            self.assertEqual(result["期"], readings[:5] + ["cuì"])
            held = result.held["期"][0]
            self.assertEqual((held["reading"], held["status"]), ("q", "held"))
            self.assertEqual(held["phonetic"]["raw"], "1-1111\t注5")
            self.assertEqual(held["pinyin"]["line"], 6)
            for token in readings[:5]:
                self.assertTrue(checker.is_tone_marked_pinyin(token, checker.pinyin_inventory({}), {token}))
            self.assertIsNone(checker.admit_syllable("q"))
            self.assertIsNone(checker.admit_syllable("pía"))

    def test_mou3_classes_keep_exclude_quarantine_and_mixed_labels(self):
        self.cns_readings_patch.stop()
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            imported = "CJK認同表意文字延伸A, CNS 14649"
            paths = self.cns_fixture(root, "ㄇㄡˇ\tmǒu\nㄇㄨˇ\tmǔ\n",
                                     "1-1111\tㄇㄡˇ\n1-1112\tㄇㄡˇ\n1-1112\tㄇㄨˇ\n"
                                     "1-1113\tㄇㄡˇ\n1-1114\tㄇㄡˇ\n10-2757\tㄇㄡˇ\n",
                                     "1-1111\t7261\n1-1112\t84DF\n1-1113\t3400\n"
                                     "1-1114\t3401\n10-2757\t2077A\n",
                                     f"1-1111\t{imported}\n1-1111\t常用國字標準字體表(edition)\n"
                                     f"1-1112\t{imported}\n1-1113\t內政部戶政用字\n"
                                     f"1-1114\t{imported}\n1-1114\t異體字字典字\n10-2757\t{imported}\n")
            digest = hashlib.sha256(paths[0].read_bytes()).hexdigest()
            with mock.patch.object(checker, "CNS_MOU3_PIN", digest, create=True):
                result = checker.cns_readings(paths)
            self.assertEqual(result, {"牡": ["mǒu"], "蓟": ["mǔ"], "㐀": [], "㐁": [], "𠝺": []})
            self.assertEqual(result.rules["cns-mou3/1"]["counts"], {"keep": 1, "exclude": 1, "quarantine": 3})
            self.assertEqual(result.held["蓟"][0]["status"], "exclude")
            self.assertEqual(result.held["𠝺"][0]["status"], "quarantine")
            evidence = result.held["㐁"][0]
            self.assertEqual(evidence["rule"], "cns-mou3/1")
            self.assertEqual(len(evidence["sources"]), 2)
            self.assertEqual(evidence["sources"][0]["archive_sha256"], digest)
            self.assertEqual(evidence["sources"][0]["member"], "CNS_source.txt")
            self.assertEqual(evidence["phonetic"]["line"], 5)

    def test_mou3_rule_refuses_another_pin_even_if_general_pin_is_changed(self):
        self.cns_readings_patch.stop()
        with tempfile.TemporaryDirectory() as directory:
            paths = self.cns_fixture(pathlib.Path(directory), "ㄇㄡˇ\tmǒu\n",
                                     "1-1111\tㄇㄡˇ\n", "1-1111\t7261\n",
                                     "1-1111\t常用國字標準字體表\n")
            with mock.patch.object(checker, "CNS_SHA256", {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in paths}):
                with self.assertRaisesRegex(ValueError, "cns-mou3/1.*pin"):
                    checker.cns_readings(paths)

    def test_sole_quarantined_mou3_is_exposed_to_outer_checker(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            table, reviewed = root / "fixture.tsv", root / "reviewed.tsv"
            table.write_text("㐀\t-\t\n")
            reviewed.write_text("")
            cns = checker.CNSReadings()
            cns["㐀"] = []
            cns.held["㐀"] = [{"reading": "mǒu", "status": "quarantine", "rule": "cns-mou3/1"}]
            fields = {name: {} for name in (*checker.READING_FIELDS, *checker.VARIANT_FIELDS)}
            with mock.patch.object(checker, "unihan_archive", return_value=object()), \
                 mock.patch.object(checker, "unihan_fields", return_value=fields), \
                 mock.patch.object(checker, "cns_readings", return_value=cns), \
                 contextlib.redirect_stdout(output := io.StringIO()), \
                 contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(checker.check([table], reviewed, authored_dir=root), 1)
            self.assertIn("quarantined cns-mou3/1 reading", output.getvalue())

    def test_sms_mandarin_prefix_order_and_syllable_admission(self):
        value = "lì,l̀粵lik6 yái,liì,yīngcùn,gěm粵ngaai4 mā,mā粵maa1"
        self.assertEqual(checker.field_readings("kSMSZD2003Readings", value), ["lì", "yái", "mā"])
        self.assertEqual(checker.field_readings("kSMSZD2003Readings", "gē粵go1 yì,ì粵ngat6"), ["gē", "yì"])
        for malformed in ("mā", "粵maa1", "mā粵maa1粵maa2"):
            self.assertEqual(checker.field_readings("kSMSZD2003Readings", malformed), [])

    def test_sms_held_tokens_retain_archive_member_and_raw_witnesses(self):
        with tempfile.TemporaryDirectory() as directory:
            archive = pathlib.Path(directory) / "Unihan.zip"
            raw = "U+516D\tkSMSZD2003Readings\tliì粵luk6 lù粵luk6"
            with zipfile.ZipFile(archive, "w") as zipped:
                zipped.writestr("Unihan_Readings.txt", raw + "\n")
            fields = checker.unihan_fields(archive, *checker.READING_FIELDS)
            self.assertIn("kSMSZD2003Readings", fields)
            self.assertEqual(fields["kSMSZD2003Readings"]["六"], "liì粵luk6 lù粵luk6")
            held = fields.held["六"][0]
            self.assertEqual((held["field"], held["reading"], held["status"]), ("kSMSZD2003Readings", "liì", "held"))
            self.assertEqual(held["witness"]["raw"], raw)
            self.assertEqual(held["witness"]["line"], 1)
            self.assertEqual(held["witness"]["archive_sha256"], hashlib.sha256(archive.read_bytes()).hexdigest())
            self.assertNotIn("lii", checker.pinyin_inventory(fields))

    def test_supported_tiers_and_foldgen_share_unified_membership(self):
        unsupported = chr(0x2B73E)
        compatible = chr(0xFA0E)
        fields = {"kMandarin": {"㐀": "mù", unsupported: "mù", compatible: "mù"}}
        tiers = checker.tiers(fields, {})
        self.assertEqual(tiers["exta"], ["㐀"])
        self.assertNotIn(unsupported, tiers["extc"])
        self.assertEqual(tiers.unicode_version, checker.unicodedata.unidata_version)
        for ch in ("㐀", unsupported, compatible, "A", chr(0x323B0)):
            self.assertEqual(checker.is_unihan_ideograph(ch), foldgen.is_unified_han(ch))
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            (root / "fixture.tsv").write_text(f"{compatible}\tmù\t\n")
            with self.assertRaisesRegex(SystemExit, "one Han ideograph"):
                foldgen.load_authored_han(root)

    def test_complete_outer_coverage_withholds_unassigned_cns_member(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            table, reviewed = root / "cns.tsv", root / "reviewed.tsv"
            table.write_text("# complete\n㐀\tmù\t\n")
            reviewed.write_text("")
            cns = {"㐀": ["mù"], chr(0x2B73E): ["mù"]}
            fields = {name: {} for name in (*checker.READING_FIELDS, *checker.VARIANT_FIELDS)}
            with mock.patch.object(checker, "unihan_archive", return_value=object()), \
                 mock.patch.object(checker, "unihan_fields", return_value=fields), \
                 mock.patch.object(checker, "cns_readings", return_value=cns), \
                 mock.patch.object(checker, "opencc_archive", return_value=root), \
                 mock.patch.object(checker, "opencc_characters", return_value={}), \
                 mock.patch.object(sys.modules["fold_han_rare"], "check_provenance", return_value=[]), \
                 mock.patch.object(sys.modules["fold_han_rare"], "read_predictions", return_value=object()), \
                 contextlib.redirect_stdout(output := io.StringIO()), \
                 contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(checker.check([table], reviewed, authored_dir=root), 0, output.getvalue())
            self.assertNotIn("\tcoverage\t", output.getvalue())

    def test_rare_tiers_are_ordered_and_disjoint(self):
        fields = {name: {} for name in (*checker.READING_FIELDS, *checker.VARIANT_FIELDS,
                                        "kZVariant", "kTGH", "kUnihanCore2020")}
        fields["kTGH"] = {"𬣙": "1"}
        fields["kUnihanCore2020"] = {"𬣙": "1", "𠀀": "1"}
        fields["kMandarin"] = {"𠀀": "hē", "𪚥": "hé"}
        with mock.patch.object(checker, "gb2312", return_value=["期"]), \
             mock.patch.object(checker, "big5_level1", return_value=[]), \
             mock.patch.object(checker, "jis_x0208", return_value=[]), \
             mock.patch.object(checker, "ks_x1001", return_value=[]), \
             mock.patch.object(checker, "big5_level2", return_value=["期", "沈"]):
            result = checker.tiers(fields, {"𫛲": {"diāo"}})
        self.assertEqual(tuple(result), tuple(name.removesuffix(".tsv") for name in checker.TIER_FILES))
        self.assertEqual(result["tgh"], ["𬣙"])
        self.assertEqual(result["core"], ["𠀀"])
        self.assertEqual(result["extb"], ["𪚥"])
        self.assertEqual(result["cns"], ["𫛲"])
        all_chars = [ch for chars in result.values() for ch in chars]
        self.assertEqual(len(all_chars), len(set(all_chars)))

    def test_complete_marker_controls_coverage_and_missing_rare_file(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            authored = root / "han"; authored.mkdir()
            for name in checker.TIER_FILES[:4]:
                (authored / name).write_text("# complete\n" if name == "gb2312.tsv" else "", encoding="utf-8")
            (authored / "tgh.tsv").write_text("# partial\n", encoding="utf-8")
            (authored / "words.tsv").write_text("", encoding="utf-8")
            reviewed = root / "reviewed.tsv"; reviewed.write_text("", encoding="utf-8")
            fields = {name: {} for name in (*checker.READING_FIELDS, *checker.VARIANT_FIELDS)}
            with mock.patch.object(checker, "unihan_archive", return_value=object()), \
                 mock.patch.object(checker, "unihan_fields", return_value=fields), \
                 mock.patch.object(checker, "opencc_archive", return_value=root / "opencc"), \
                 mock.patch.object(checker, "opencc_characters", return_value={}), \
                 mock.patch.object(checker, "tiers", return_value={"gb2312": ["期"], "tgh": ["𬣙"]}), \
                 mock.patch.object(checker, "cedict_archive", return_value=object()), \
                 mock.patch.object(checker, "cedict_words", return_value=("date", {})), \
                 mock.patch.object(checker, "DEFAULT_UNIHAN_DIR", root), \
                 mock.patch.object(checker, "word_character_data", return_value=({}, {})), \
                 contextlib.redirect_stdout(output := io.StringIO()), \
                 contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(checker.main(["check", "--authored", str(authored), "--reviewed", str(reviewed)]), 1)
            self.assertEqual(output.getvalue().count("\tcoverage\t"), 1)
            self.assertIn("期", output.getvalue())

    def test_cns_attestation_family_targets_and_variant_guard(self):
        fields = {name: {} for name in (*checker.READING_FIELDS, *checker.VARIANT_FIELDS,
                                        "kZVariant", "kTGH", "kUnihanCore2020",
                                        "kSemanticVariant", "kSpecializedSemanticVariant")}
        fields["kSimplifiedVariant"].update({"訏": "U+2C8D9", "鵰": "U+2B6F2", "瑙": "U+3087B"})
        fields["kTGH"]["𬣙"] = "1"
        fields["kSemanticVariant"].update({"𠀀": "U+671F", "𠀁": "U+671F U+6C88"})
        fields["kMandarin"].update({"期": "qī", "𠀀": "qī", "𠀁": "qī"})
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            authored = root / "han"; authored.mkdir()
            (authored / "gb2312.tsv").write_text("期\tqī\t\n沈\tshěn\t\n", encoding="utf-8")
            rare = authored / "tgh.tsv"
            rare.write_text("訏\t-\t\n鵰\t-\t𫛲\n瑙\t-\t𰡻\n𠀀\tqī\t期\n𠀁\tqī\t期\n", encoding="utf-8")
            reviewed = root / "reviewed.tsv"; reviewed.write_text("", encoding="utf-8")
            with mock.patch.object(checker, "unihan_archive", return_value=object()), \
                 mock.patch.object(checker, "unihan_fields", return_value=fields), \
                 mock.patch.object(checker, "cns_readings", return_value={"沈": {"shěn"}, "期": {"qī"}}), \
                 mock.patch.object(checker, "opencc_archive", return_value=root / "opencc"), \
                 mock.patch.object(checker, "opencc_characters", return_value={"鵰": ["雕", "𫛲"]}), \
                 mock.patch.object(checker, "tiers", return_value={"gb2312": ["期", "沈"], "tgh": []}), \
                 contextlib.redirect_stdout(output := io.StringIO()), \
                 contextlib.redirect_stderr(io.StringIO()):
                checker.check([authored / "gb2312.tsv", rare], reviewed, authored_dir=authored)
            findings = [line.split("\t") for line in output.getvalue().splitlines()]
            family = {(row[2], row[5]) for row in findings if row[3] == "family-target"}
            self.assertEqual(family, {("訏", "𬣙"), ("鵰", "雕"), ("瑙", "-")})
            guards = [row[2] for row in findings if row[3] == "variant-guard"]
            self.assertEqual(guards, ["𠀁"])
            self.assertFalse(any(row[2] == "沈" and row[3] in {"unattested", "tone"} for row in findings))

    def test_opencc_download_publishes_only_verified_bytes(self):
        with tempfile.TemporaryDirectory() as directory:
            tools_cache = pathlib.Path(directory)
            cache = tools_cache / "opencc-1.4.2/TSCharacters.txt"
            def download(_url, destination):
                pathlib.Path(destination).write_bytes(b"partial")
            with mock.patch.object(checker, "TOOLS_CACHE", tools_cache), \
                 mock.patch.object(checker, "OPENCC_SHA256", hashlib.sha256(b"complete").hexdigest()), \
                 mock.patch.object(checker.urllib.request, "urlretrieve", side_effect=download):
                with self.assertRaisesRegex(ValueError, "sha256"):
                    checker.opencc_archive()
                self.assertFalse(cache.exists())
                self.assertEqual(list(cache.parent.iterdir()), [])
            with mock.patch.object(checker, "TOOLS_CACHE", tools_cache), \
                 mock.patch.object(checker, "OPENCC_SHA256", hashlib.sha256(b"complete").hexdigest()), \
                 mock.patch.object(checker.urllib.request, "urlretrieve", side_effect=lambda _, dest: pathlib.Path(dest).write_bytes(b"complete")):
                self.assertEqual(checker.opencc_archive(), cache)
            self.assertEqual(cache.read_bytes(), b"complete")

    def test_edge_particles_at_word_boundaries_and_reviewed_keys(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            authored = root / "authored"
            authored.mkdir()
            (authored / "han.tsv").write_text("", encoding="utf-8")
            unihan = root / "unihan"
            unihan.mkdir()
            (unihan / "han_pinyin.tsv").write_text("", encoding="utf-8")
            (unihan / "han_simplified.tsv").write_text("", encoding="utf-8")
            words = root / "words.tsv"
            words.write_text("的哥\tdī gē\n的哥\tdī gē\tde gē\n沉着\tchén zhuó\n好的人\thǎo de rén\n暖和\tnuǎn huo\tnuǎn hé\n",
                             encoding="utf-8")
            with mock.patch.object(checker, "DEFAULT_UNIHAN_DIR", unihan):
                findings, counts = checker.check_words(words, authored, {},
                    {"di", "ge", "de", "chen", "zhuo", "hao", "ren", "nuan", "huo", "he"}, set(), set())
                reviewed, reviewed_counts = checker.check_words(words, authored, {},
                    {"di", "ge", "de", "chen", "zhuo", "hao", "ren", "nuan", "huo", "he"}, set(),
                    {("的哥", "edge-particle", "dī gē", "first:的 de"),
                     ("沉着", "edge-particle", "other", "last:着 zhe")})
        edges = [finding for finding in findings if finding[3] == "edge-particle"]
        self.assertEqual([(f[1], f[2], f[5]) for f in edges],
                         [("1", "的哥", "first:的 de"), ("3", "沉着", "last:着 zhe")])
        self.assertEqual(counts["edge-particle"], 2)
        self.assertEqual(reviewed_counts["edge-particle"], 1)
        self.assertEqual([f[2] for f in reviewed if f[3] == "edge-particle"], ["沉着"])

    def test_opencc_disagreements_and_bad_hash(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            reference = root / "TSCharacters.txt"
            reference.write_text("# comment\n傳\t传\n發\t发 髮\n說\t说\n", encoding="utf-8")
            authored = root / "gb2312.tsv"
            authored.write_text("傳\tchuán\t傳\n發\tfā\t髮\n妳\tnǐ\t你\n說\tshuō\t说\n", encoding="utf-8")
            reviewed = root / "reviewed.tsv"
            reviewed.write_text("", encoding="utf-8")
            fields = {name: {} for name in (*checker.READING_FIELDS, *checker.VARIANT_FIELDS)}
            output = io.StringIO()
            with (mock.patch.object(checker, "OPENCC_SHA256", hashlib.sha256(reference.read_bytes()).hexdigest()),
                  mock.patch.object(checker, "unihan_archive", return_value=object()),
                  mock.patch.object(checker, "unihan_fields", return_value=fields),
                  mock.patch.object(checker, "tiers", return_value={}),
                  contextlib.redirect_stdout(output), contextlib.redirect_stderr(io.StringIO())):
                checker.check([authored], reviewed, opencc_path=reference)
            findings = [line.split("\t") for line in output.getvalue().splitlines() if "\topencc\t" in line]
            self.assertEqual([(f[2], f[4], f[5]) for f in findings],
                             [("傳", "傳", "传"), ("發", "髮", "发/髮")])
            output = io.StringIO()
            error = io.StringIO()
            with contextlib.redirect_stdout(output), contextlib.redirect_stderr(error):
                result = checker.main(["check", "--opencc", str(reference), str(authored)])
            self.assertEqual(result, 2)
            self.assertEqual(output.getvalue(), "")
            self.assertIn("sha256", error.getvalue())

    def test_directory_mode_counts_both_new_kinds(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            authored = root / "authored"
            authored.mkdir()
            for name in checker.TIER_FILES:
                (authored / name).write_text("傳\tchuán\t\n" if name == "gb2312.tsv" else "",
                                             encoding="utf-8")
            (authored / "words.tsv").write_text("的哥\tdī gē\n", encoding="utf-8")
            reviewed = root / "reviewed.tsv"
            reviewed.write_text("", encoding="utf-8")
            reference = root / "TSCharacters.txt"
            reference.write_text("傳\t传\n", encoding="utf-8")
            unihan = root / "unihan"
            unihan.mkdir()
            (unihan / "han_pinyin.tsv").write_text("", encoding="utf-8")
            (unihan / "han_simplified.tsv").write_text("", encoding="utf-8")
            fields = {name: {} for name in (*checker.READING_FIELDS, *checker.VARIANT_FIELDS)}
            output, summary = io.StringIO(), io.StringIO()
            with (mock.patch.object(checker, "OPENCC_SHA256", hashlib.sha256(reference.read_bytes()).hexdigest()),
                  mock.patch.object(checker, "DEFAULT_UNIHAN_DIR", unihan),
                  mock.patch.object(checker, "unihan_archive", return_value=object()),
                  mock.patch.object(checker, "unihan_fields", return_value=fields),
                  mock.patch.object(checker, "tiers", return_value={}),
                  mock.patch.object(checker, "cedict_archive", return_value=object()),
                  mock.patch.object(checker, "cedict_words", return_value=("date", {})),
                  contextlib.redirect_stdout(output), contextlib.redirect_stderr(summary)):
                result = checker.main(["check", "--authored", str(authored),
                                       "--reviewed", str(reviewed), "--opencc", str(reference)])
            self.assertEqual(result, 1)
            self.assertIn("opencc=1", summary.getvalue())
            self.assertIn("edge-particle=1", summary.getvalue())
            self.assertEqual(sum("\topencc\t" in line for line in output.getvalue().splitlines()), 1)
            self.assertEqual(sum("\tedge-particle\t" in line for line in output.getvalue().splitlines()), 1)

    def test_simplification_chains_resolve_to_terminals_and_reject_cycles(self):
        self.assertEqual(
            foldgen.resolve_simplification_chains({"鉅": "钜", "钜": "巨", "鯰": "鲶", "鲶": "鲇"}),
            {"鉅": "巨", "钜": "巨", "鯰": "鲇", "鲶": "鲇"},
        )
        with self.assertRaisesRegex(ValueError, "simplification cycle"):
            foldgen.resolve_simplification_chains({"鉅": "钜", "钜": "鉅"})

    def test_reviewed_suppression_includes_the_reference(self):
        with tempfile.TemporaryDirectory() as directory:
            reviewed_path = pathlib.Path(directory) / "reviewed.tsv"
            reviewed_path.write_text("掺\tmissing\tchān\tcàn\tarchaic reading\n", encoding="utf-8")
            reviewed = checker.read_reviewed(reviewed_path)

        rejected = ("path", "1", "掺", "missing", "chān", "càn")
        distinct = ("path", "1", "掺", "missing", "chān", "shǎn")
        self.assertIn(checker.finding_key(rejected), reviewed)
        self.assertNotIn(checker.finding_key(distinct), reviewed)

    def test_word_loader_skips_character_tables_and_checks_word_rows(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            (root / "han.tsv").write_text("好\thǎo\t\n", encoding="utf-8")
            words = root / "words.tsv"
            words.write_text("# word readings\n你\tnǐ\n", encoding="utf-8")

            entries, _ = foldgen.load_authored_han(root)
            self.assertEqual(entries, {"好": (["hao"], "")})
            self.assertEqual(checker.authored_ideographs(root), {"好"})
            self.assertEqual(foldgen.load_han_words(words, {}), {"你": ("ni", "")})

            words.write_text("# word readings\n行程\txíng chéng\tháng chéng\n", encoding="utf-8")
            self.assertEqual(foldgen.load_han_words(words, {}), {"行程": ("xing cheng", "hang cheng")})

            words.write_text("# word readings\n你好\tnǐ\n", encoding="utf-8")
            with self.assertRaisesRegex(SystemExit, r"words.tsv:2: 2 characters but 1 syllables"):
                foldgen.load_han_words(words, {})

            words.write_text("# word readings\n樂隊\tlè duì\n乐队\tyuè duì\n", encoding="utf-8")
            self.assertEqual(foldgen.load_han_words(words, {"樂": "乐", "隊": "队"}),
                             {"乐队": ("le dui", "yue dui")})

            words.write_text("樂隊\tlè duì\n乐队\tlè duì\n", encoding="utf-8")
            self.assertEqual(foldgen.load_han_words(words, {"樂": "乐", "隊": "队"}),
                             {"乐队": ("le dui", "")})

            words.write_text("樂隊\tlè duì\n樂隊\tyuè duì\n", encoding="utf-8")
            with self.assertRaisesRegex(SystemExit, "duplicate Han word"):
                foldgen.load_han_words(words, {"樂": "乐", "隊": "队"})

            words.write_text("樂隊\tlè duì\n乐队\tyuè duì\tlè duì\n", encoding="utf-8")
            self.assertEqual(foldgen.load_han_words(words, {"樂": "乐", "隊": "队"}),
                             {"乐队": ("le dui", "yue dui")})
            words.write_text("樂隊\tlè duì\n乐队\tyuè duì\tlē duì\n", encoding="utf-8")
            # Tone differences collapse to the same toneless reading.
            self.assertEqual(foldgen.load_han_words(words, {"樂": "乐", "隊": "队"}),
                             {"乐队": ("le dui", "yue dui")})
            words.write_text("樂隊\tlè duì\n乐队\tyuè duì\n樂队\tlào duì\n", encoding="utf-8")
            with self.assertRaisesRegex(SystemExit, r"樂队.*樂隊.*at most two readings"):
                foldgen.load_han_words(words, {"樂": "乐", "隊": "队"})

            words.write_text("# word readings\n你好\tnǐ hǎo\tnǐ\n", encoding="utf-8")
            with self.assertRaisesRegex(SystemExit, r"words.tsv:2: second reading: 2 characters but 1 syllables"):
                foldgen.load_han_words(words, {})

            words.write_text("# word readings\n你\tnǐ\tnǐ\n", encoding="utf-8")
            with self.assertRaisesRegex(SystemExit, r"words.tsv:2: second reading must differ from the first"):
                foldgen.load_han_words(words, {})

            words.write_text("# word readings\n你好\tnǐ hǎo\tnǐ hào\textra\n", encoding="utf-8")
            with self.assertRaisesRegex(SystemExit, r"words.tsv:2: expected 2 or 3 tab-separated fields"):
                foldgen.load_han_words(words, {})

    def test_second_word_reading_is_checked_against_characters_and_cedict(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            authored = root / "authored"
            authored.mkdir()
            (authored / "han.tsv").write_text(
                "行\txíng háng\t\n程\tchéng\t\n重\tchóng zhòng\t\n庆\tqìng\t\n",
                encoding="utf-8",
            )
            unihan = root / "unihan"
            unihan.mkdir()
            (unihan / "han_pinyin.tsv").write_text("", encoding="utf-8")
            (unihan / "han_simplified.tsv").write_text("", encoding="utf-8")
            words = root / "words.tsv"
            words.write_text(
                "行程\txíng chéng\thóng chéng\n重庆\tchóng qìng\tchóng qìng\n",
                encoding="utf-8",
            )

            with mock.patch.object(checker, "DEFAULT_UNIHAN_DIR", unihan):
                findings, counts = checker.check_words(
                    words,
                    authored,
                    {"行程": {("xing", "cheng")}, "重庆": {("chong", "qing")}},
                    {"xing", "hang", "cheng", "hong", "chong", "zhong", "qing"},
                    set(),
                    set(),
                )

        self.assertEqual(counts["format"], 1)
        self.assertEqual(counts["reading"], 1)
        self.assertEqual(counts["cedict"], 1)
        self.assertIn((str(words), "1", "行程", "reading", "hóng", "xing hang"), findings)
        self.assertIn((str(words), "1", "行程", "cedict", "hóng chéng", "xing cheng"), findings)
        self.assertIn(
            (str(words), "2", "重庆", "format", "chóng qìng", "a distinct second reading"), findings
        )

    def test_cedict_extra_reports_each_missing_word_reading_and_can_be_suppressed(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            authored = root / "authored"
            authored.mkdir()
            (authored / "han.tsv").write_text(
                "长\tcháng zhǎng\t\n城\tchéng\t\n", encoding="utf-8",
            )
            unihan = root / "unihan"
            unihan.mkdir()
            (unihan / "han_pinyin.tsv").write_text("", encoding="utf-8")
            (unihan / "han_simplified.tsv").write_text("", encoding="utf-8")
            words = root / "words.tsv"
            words.write_text("长城\tcháng chéng\tzhǎng chéng\n", encoding="utf-8")
            references = {"长城": {("chang", "cheng"), ("zhang", "cheng"), ("chang", "chengx")}}
            with mock.patch.object(checker, "DEFAULT_UNIHAN_DIR", unihan):
                findings, counts = checker.check_words(
                    words, authored, references, {"chang", "zhang", "cheng"}, set(), set(),
                )
                suppressed, suppressed_counts = checker.check_words(
                    words, authored, references, {"chang", "zhang", "cheng"}, set(),
                    {("长城", "cedict-extra", "cháng chéng; zhǎng chéng", "chang chengx")},
                )
        finding = (str(words), "1", "长城", "cedict-extra", "cháng chéng; zhǎng chéng", "chang chengx")
        self.assertIn(finding, findings)
        self.assertEqual(counts["cedict-extra"], 1)
        self.assertNotIn(finding, suppressed)
        self.assertEqual(suppressed_counts["cedict-extra"], 0)

    def test_cedict_indexes_both_spellings_and_prints_its_date_line(self):
        with tempfile.TemporaryDirectory() as directory:
            archive = pathlib.Path(directory) / "cedict.zip"
            with checker.zipfile.ZipFile(archive, "w") as zipped:
                zipped.writestr(
                    "cedict_ts.u8",
                    "#! date=2026-09-26T00:33:45Z\n樂隊 乐队 [yue4 dui4] /band/\n",
                )
            date_line, words = checker.cedict_words(archive)

        self.assertEqual(date_line, "#! date=2026-09-26T00:33:45Z")
        self.assertEqual(words, {"乐队": {("yue", "dui")}, "樂隊": {("yue", "dui")}})

    def test_traditional_word_uses_cedict_and_joined_key_checks_first_reading(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            authored = root / "authored"
            authored.mkdir()
            (authored / "han.tsv").write_text(
                "樂\tlè yuè\t乐\n乐\tyuè\t\n隊\tduì\t队\n队\tduì\t\n",
                encoding="utf-8")
            unihan = root / "unihan"
            unihan.mkdir()
            (unihan / "han_pinyin.tsv").write_text("", encoding="utf-8")
            (unihan / "han_simplified.tsv").write_text("", encoding="utf-8")
            archive = root / "cedict.zip"
            with checker.zipfile.ZipFile(archive, "w") as zipped:
                zipped.writestr("cedict_ts.u8", "樂隊 乐队 [le4 dui4] /music/\n")
            _, cedict = checker.cedict_words(archive)
            words = root / "words.tsv"
            words.write_text("樂隊\tlè duì\n乐队\tyuè duì\n乐隊\tlè duì\n",
                             encoding="utf-8")
            with mock.patch.object(checker, "DEFAULT_UNIHAN_DIR", unihan):
                findings, counts = checker.check_words(
                    words, authored, cedict, {"le", "yue", "dui"}, set(), set())
            self.assertEqual(counts["duplicate"], 1)
            self.assertFalse(any(f[1] == "2" and f[3] == "duplicate" for f in findings))
            self.assertIn((str(words), "3", "乐隊", "duplicate", "乐隊",
                           f"樂隊 at {words}:1"), findings)
            self.assertFalse(any(f[2] == "樂隊" and f[3] in ("format", "joined-key", "uncommon")
                                 for f in findings))
            self.assertFalse(any(f[2] == "樂隊" and f[3] == "cedict" for f in findings))

            words.write_text("乐队\tyuè duì\n", encoding="utf-8")
            with mock.patch.object(checker, "DEFAULT_UNIHAN_DIR", unihan):
                findings, _ = checker.check_words(
                    words, authored, cedict, {"le", "yue", "dui"}, set(), set())
            self.assertIn((str(words), "1", "乐队", "joined-key", "yuè duì", "樂=le"), findings)

    def test_traditional_word_is_valid_and_uses_traditional_cedict_headword(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            authored = root / "authored"
            authored.mkdir()
            (authored / "han.tsv").write_text(
                "樂\tyuè\t乐\n隊\tduì\t队\n", encoding="utf-8")
            unihan = root / "unihan"
            unihan.mkdir()
            (unihan / "han_pinyin.tsv").write_text("", encoding="utf-8")
            (unihan / "han_simplified.tsv").write_text("", encoding="utf-8")
            archive = root / "cedict.zip"
            with checker.zipfile.ZipFile(archive, "w") as zipped:
                zipped.writestr("cedict_ts.u8", "樂隊 乐队 [yue4 dui4] /band/\n")
            _, cedict = checker.cedict_words(archive)
            words = root / "words.tsv"
            words.write_text("樂隊\tyuè duì\n", encoding="utf-8")
            with mock.patch.object(checker, "DEFAULT_UNIHAN_DIR", unihan):
                findings, _ = checker.check_words(
                    words, authored, cedict, {"yue", "dui"}, set(), set())
            self.assertFalse(any(f[3] in ("format", "cedict", "uncommon") for f in findings))

    def test_joined_key_requires_missing_first_source_reading(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            authored = root / "authored"
            authored.mkdir()
            (authored / "han.tsv").write_text(
                "樂\tlè yuè\t乐\n乐\tyuè\t\n队\tduì\t\n", encoding="utf-8")
            unihan = root / "unihan"
            unihan.mkdir()
            (unihan / "han_pinyin.tsv").write_text("", encoding="utf-8")
            (unihan / "han_simplified.tsv").write_text("", encoding="utf-8")
            words = root / "words.tsv"
            words.write_text("乐队\tyuè duì\n", encoding="utf-8")
            with mock.patch.object(checker, "DEFAULT_UNIHAN_DIR", unihan):
                missing, _ = checker.check_words(
                    words, authored, {}, {"le", "yue", "dui"}, set(), set())
                words.write_text("乐队\tyuè duì\tlè duì\n", encoding="utf-8")
                carried, _ = checker.check_words(
                    words, authored, {}, {"le", "yue", "dui"}, set(), set())
                (authored / "han.tsv").write_text(
                    "樂\tyuè lè\t乐\n乐\tyuè\t\n队\tduì\t\n", encoding="utf-8")
                words.write_text("乐队\tyuè duì\n", encoding="utf-8")
                secondary_only, _ = checker.check_words(
                    words, authored, {}, {"le", "yue", "dui"}, set(), set())
            self.assertIn((str(words), "1", "乐队", "joined-key", "yuè duì", "樂=le"), missing)
            self.assertFalse(any(f[3] == "joined-key" for f in carried))
            self.assertFalse(any(f[3] == "joined-key" for f in secondary_only))

    def test_word_findings_cover_duplicates_readings_cedict_and_uncommon(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            authored = root / "authored"
            authored.mkdir()
            (authored / "han.tsv").write_text(
                "重\tchóng zhòng\t\n庆\tqìng\t\n行\txíng háng\t\n程\tchéng\t\n"
                "罕\thǎn\t\n见\tjiàn\t\n",
                encoding="utf-8",
            )
            unihan = root / "unihan"
            unihan.mkdir()
            (unihan / "han_pinyin.tsv").write_text("", encoding="utf-8")
            (unihan / "han_simplified.tsv").write_text("", encoding="utf-8")
            words = root / "words.tsv"
            words.write_text(
                "重庆\tchóng qìng\n重庆\tchóng qìng\n行程\thóng chéng\n罕见\thǎn jiàn\n",
                encoding="utf-8",
            )
            with mock.patch.object(checker, "DEFAULT_UNIHAN_DIR", unihan):
                findings, counts = checker.check_words(
                    words,
                    authored,
                    {"重庆": {("chong", "qing")}, "行程": {("xing", "cheng")}},
                    {"chong", "zhong", "qing", "xing", "hang", "hong", "cheng", "han", "jian"},
                    set(),
                    set(),
                )
                suppressed_findings, suppressed_counts = checker.check_words(
                    words,
                    authored,
                    {"重庆": {("chong", "qing")}, "行程": {("xing", "cheng")}},
                    {"chong", "zhong", "qing", "xing", "hang", "hong", "cheng", "han", "jian"},
                    set(),
                    {("行程", "reading", "hóng", "xing hang")},
                )

        self.assertEqual(counts["format"], 1)
        self.assertEqual(counts["reading"], 1)
        self.assertEqual(counts["cedict"], 1)
        self.assertEqual(counts["uncommon"], 1)
        self.assertIn((str(words), "3", "行程", "reading", "hóng", "xing hang"), findings)
        self.assertIn((str(words), "3", "行程", "cedict", "hóng chéng", "xing cheng"), findings)

        self.assertEqual(suppressed_counts["reading"], 0)
        self.assertFalse(any(finding[3] == "reading" for finding in suppressed_findings))

    def test_directory_mode_requires_every_tier_but_explicit_files_are_scoped(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            empty = root / "empty"
            empty.mkdir()
            partial = root / "partial"
            partial.mkdir()
            for name in ("gb2312.tsv", "big5.tsv", "ksx.tsv"):
                (partial / name).write_text("", encoding="utf-8")

            for authored, missing in (
                (empty, checker.TIER_FILES[:4]),
                (partial, ("jis.tsv",)),
                (root / "missing", checker.TIER_FILES[:4]),
            ):
                stderr = io.StringIO()
                with contextlib.redirect_stderr(stderr):
                    result = checker.main(["check", "--authored", str(authored)])
                self.assertEqual(result, 2)
                for name in missing:
                    self.assertIn(name, stderr.getvalue())

            explicit = pathlib.Path(directory) / "one.tsv"
            explicit.write_text("", encoding="utf-8")
            with mock.patch.object(checker, "check", return_value=0) as check:
                self.assertEqual(checker.main(["check", "--authored", str(authored), str(explicit)]), 0)
            self.assertEqual(check.call_args.args[0], [explicit])

            words_file = root / "external-words.tsv"
            with mock.patch.object(checker, "check", return_value=0) as check:
                self.assertEqual(
                    checker.main([
                        "check", "--authored", str(partial), "--words", str(words_file), str(explicit),
                    ]),
                    0,
                )
            self.assertEqual(check.call_args.args[2], words_file)
            self.assertEqual(check.call_args.args[3], partial)

    def test_every_reading_tone_uses_exact_attestation_across_variants(self):
        fields = {name: {} for name in (*checker.READING_FIELDS, *checker.VARIANT_FIELDS)}
        fields["kMandarin"].update({"长": "cháng", "吗": "ma", "哪": "nǎ"})
        fields["kTGHZ2013"].update({"长": "长:zhǎng", "哪": "哪:nǎ"})
        fields["kSimplifiedVariant"]["長"] = "U+957F"

        with tempfile.TemporaryDirectory() as directory:
            authored = pathlib.Path(directory) / "authored.tsv"
            authored.write_text(
                "長\tcháng zhàng\t长\n吗\tma\t\n哪\tna\t\n",
                encoding="utf-8",
            )
            reviewed = pathlib.Path(directory) / "reviewed.tsv"
            reviewed.write_text("", encoding="utf-8")
            stdout = io.StringIO()
            stderr = io.StringIO()
            with (
                mock.patch.object(checker, "unihan_archive", return_value=object()),
                mock.patch.object(checker, "unihan_fields", return_value=fields),
                mock.patch.object(checker, "tiers", return_value={}),
                contextlib.redirect_stdout(stdout),
                contextlib.redirect_stderr(stderr),
            ):
                result = checker.check([authored], reviewed)

        tone_findings = [line.split("\t") for line in stdout.getvalue().splitlines() if "\ttone\t" in line]
        self.assertEqual(result, 1)
        self.assertEqual({(row[2], row[4], row[5]) for row in tone_findings},
                         {("長", "zhàng", "zhǎng"), ("哪", "na", "nǎ")})
        self.assertNotIn("吗", {row[2] for row in tone_findings})


    def test_archaic_applies_to_readings_after_the_first(self):
        fields = {name: {} for name in (*checker.READING_FIELDS, *checker.VARIANT_FIELDS)}
        fields["kHanyuPinyin"].update({"夲": "10001.010:běn", "房": "10002.020:fáng,páng"})
        fields["kMandarin"].update({"夲": "běn", "房": "fáng"})
        fields["kTGHZ2013"]["房"] = "房:fáng"

        with tempfile.TemporaryDirectory() as directory:
            authored = pathlib.Path(directory) / "authored.tsv"
            authored.write_text("夲\tběn\t本\n房\tfáng páng\t\n", encoding="utf-8")
            reviewed = pathlib.Path(directory) / "reviewed.tsv"
            reviewed.write_text("", encoding="utf-8")
            stdout = io.StringIO()
            with (
                mock.patch.object(checker, "unihan_archive", return_value=object()),
                mock.patch.object(checker, "unihan_fields", return_value=fields),
                mock.patch.object(checker, "tiers", return_value={}),
                contextlib.redirect_stdout(stdout),
                contextlib.redirect_stderr(io.StringIO()),
            ):
                checker.check([authored], reviewed)

        archaic = {(row.split("\t")[2], row.split("\t")[4]) for row in stdout.getvalue().splitlines()
                   if "\tarchaic\t" in row}
        self.assertEqual(archaic, {("房", "páng")})

if __name__ == "__main__":
    FoldHanRareTests = load_tool("test_fold_han_rare", ROOT / "tests" / "test_fold_han_rare.py").FoldHanRareTests
    unittest.main()

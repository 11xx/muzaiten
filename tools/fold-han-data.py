#!/usr/bin/env python3
"""Generate Unihan-based Han folds and check authored Han tables.

`generate` writes the per-character pinyin and simplified mappings in
`src/search/fold/unihan/`. Ideographs listed in authored Han tables are
excluded from both generated files. The pinned Unihan archive is checked
before its fields are used. Its reference version is independent of Python's
`unicodedata.unidata_version`. Generated keys and mapping targets must lie in `IDEOGRAPH_BLOCKS`
and have category `Lo` in the running Python's Unicode database; `generate`
reports entries inside `IDEOGRAPH_BLOCKS` that fail the runtime category check
and fails non-zero unless `--allow-runtime-drops` is passed. Reproducing
output requires the same reference, authored tables, and runtime categories.

`check` validates authored rows against Unihan 18.0.0, CNS 11643, and OpenCC.
A reading is attested when either reading reference gives it for the character
or its simplified or traditional counterpart. Later readings known only to
Unihan's Hanyu Da Zidian are reported as archaic. The checker verifies exact
tones, coverage for files marked `# complete`, variant families and guarded
semantic variants, then applies exact reviewed-disagreement suppressions. Authored
rows use `ideograph<TAB>readings<TAB>simplified`; readings are tone-marked
Mandarin pinyin or `-`, and the simplified field is empty when no form applies.
Reviewed rows use `ideograph-or-word<TAB>kind<TAB>ours<TAB>reference<TAB>reason`.
Rare tiers require per-reading and per-mapping provenance and pinned blind
prediction logs. Marked essential tables use the same audit. Provenance is
checked by `fold-han-rare.py`; its records are developer inputs, not build data.
The rare-table audit classifies unique attested D1 OpenCC disagreements before
blocking counts. Original informational tuples have a `# informational: ` prefix.
Directory mode requires the four essential tier files and checks each existing
rare-tier file; explicit FILE arguments select the character files. The checker
also checks `words.tsv`, whose rows use
words in any spelling and one or two tone-marked readings, against authored or
Unihan character readings and CC-CEDICT. It caches CC-CEDICT under
`$XDG_CACHE_HOME/muzaiten-tools/` (`~/.cache/muzaiten-tools/` by default), never copies it into the repository, and prints its date
line with word findings.

Usage: tools/fold-han-data.py [generate] [--unihan Unihan.zip]
                              [--authored DIR] [--allow-runtime-drops] [output-dir]
       tools/fold-han-data.py check [--authored DIR] [--reviewed FILE]
                                    [--words FILE] [FILE ...]
"""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import pathlib
import re
import sys
import tempfile
import unicodedata
import urllib.request
import zipfile
from collections import Counter, defaultdict

UNIHAN_VERSION = "18.0.0"
UNIHAN_SHA256 = "4c93ea9c1f636451729a840978f1667a53886af37ba854fdcce109721c63d43e"
UNIHAN_URL = f"https://www.unicode.org/Public/{UNIHAN_VERSION}/ucd/Unihan.zip"
CEDICT_URL = "https://www.mdbg.net/chinese/export/cedict/cedict_1_0_ts_utf-8_mdbg.zip"
OPENCC_URL = "https://raw.githubusercontent.com/BYVoid/OpenCC/025f371dc76b598d77384fbdab90c937471844d8/data/dictionary/TSCharacters.txt"
OPENCC_SHA256 = "737c21c66f55a419dd6956cb3089476cdefc5a36877452631617696df1e5d925"
CNS_URL = "https://www.cns11643.gov.tw/opendata/"
CNS_SHA256 = {"Properties.zip": "3d56ef14cc8099893245dac58fe4718d2fa64812b9159352a98a4588ad3efa5c",
              "MapingTables.zip": "4502fcf7b433d679dee51127298929543ec7f4aa99be93cd219df1552bc3d2bf"}
CNS_MOU3_RULE = "cns-mou3/1"
CNS_MOU3_PIN = "3d56ef14cc8099893245dac58fe4718d2fa64812b9159352a98a4588ad3efa5c"
CNS_MOU3_COUNTS = {"keep": 22, "exclude": 3860, "quarantine": 130}
CNS_MOU3_STANDARD_PREFIXES = ("常用國字標準字體表", "次常用字國字標準字體表", "罕用國字標準字體表", "異體國字字表")
CNS_MOU3_IMPORTS = {"CJK認同表意文字延伸B(《CNS 11643》96年公布)",
                    "CJK認同表意文字延伸A, CNS 14649", "CJK認同表意文字, CNS 14649"}
CNS_MOU3_QUARANTINE = {"10-2757", "10-2759", "10-2F49", "10-337B", "10-3A7B", "10-4870", "11-4231", "11-4555"}

ROOT = pathlib.Path(__file__).resolve().parent.parent
FOLD_DIR = ROOT / "src" / "search" / "fold"
DEFAULT_AUTHORED_DIR = FOLD_DIR / "tables" / "han"
DEFAULT_UNIHAN_DIR = FOLD_DIR / "unihan"
DEFAULT_REVIEWED_FILE = ROOT / "tools" / "fold-han-reviewed.tsv"
CEDICT_CACHE_FILE = "cedict.zip"
# Reference downloads, kept apart from the application's own cache directory.
TOOLS_CACHE = pathlib.Path(os.environ.get("XDG_CACHE_HOME") or pathlib.Path.home() / ".cache") / "muzaiten-tools"

if "foldgen" not in sys.modules:
    _foldgen_spec = importlib.util.spec_from_file_location("foldgen", ROOT / "tools" / "foldgen.py")
    _foldgen = importlib.util.module_from_spec(_foldgen_spec)
    sys.modules["foldgen"] = _foldgen
    _foldgen_spec.loader.exec_module(_foldgen)
foldgen = sys.modules["foldgen"]
IDEOGRAPH_BLOCKS = foldgen.UNIFIED_HAN_RANGES
# Unihan 18 relations include Extension J; output membership uses IDEOGRAPH_BLOCKS.
REFERENCE_IDEOGRAPH_BLOCKS = [*IDEOGRAPH_BLOCKS, (0x323B0, 0x3347F)]

READING_FIELDS = (
    "kMandarin", "kHanyuPinyin", "kXHC1983", "kTGHZ2013", "kHanyuPinlu", "kSMSZD2003Readings",
)
ATTESTING_FIELDS = READING_FIELDS
MODERN_DICTIONARY_FIELDS = ("kTGHZ2013", "kXHC1983")
# Evidence of current use; a reading only kHanyuPinyin (Hanyu Da Zidian, a
# historical dictionary) attests is reported as archaic.
CURRENT_FIELDS = ("kMandarin", "kXHC1983", "kTGHZ2013", "kHanyuPinlu", "kSMSZD2003Readings")
VARIANT_FIELDS = ("kSimplifiedVariant", "kTraditionalVariant")
TONE_MARKS = {"\u0304", "\u0301", "\u030c", "\u0300"}
DIACRITIC = "\u0308"
PINYIN_CIRCUMFLEX = "\u0302"
SPACING_CARON = "\u02c7"

# Syllable bases in the pinned Unihan 18 reading fields, plus exceptional CNS classes.
MANDARIN_SYLLABLES = set((
    "a ai an ang ao ba bai ban bang bao bei ben beng bi bian biang biao bie bin bing bo bong bu ca cai "
    "can cang cao ce cei cen ceng cha chai chan chang chao che chen cheng chi chong chou chu chua chuai "
    "chuan chuang chui chun chuo ci cong cou cu cuan cui cun cuo da dai dan dang dao de dei den deng di "
    "dia dian diao die din ding diu dong dou du duan dui dun duo e ei en eng er fa fan fang fei fen feng "
    "fiao fo fou fu ga gai gan gang gao ge gei gen geng gong gou gu gua guai guan guang gue gui gun guo "
    "ha hai han hang hao he hei hen heng hm hng hong hou hu hua huai huan huang hui hun huo ji jia jian "
    "jiang jiao jie jin jing jiong jiu ju juan jue jun ka kai kan kang kao ke kei ken keng kong kou ku "
    "kua kuai kuan kuang kui kun kuo la lai lan lang lao le lei len leng li lia lian liang liao lie lin "
    "ling liu lo long lou lu luan lue lun luo m ma mai man mang mao me mei men meng mi mian miao mie min "
    "ming miu mo mou mu n na nai nan nang nao ne nei nen neng ng ni nia nian niang niao nie nin ning niu "
    "nong nou nu nuan nue nui nun nuo o ou pa pai pan pang pao pei pen peng pi pia pian piao pie pin ping "
    "po pou pu qi qia qian qiang qiao qie qin qing qiong qiu qu quan que qun r ran rang rao re ren reng "
    "ri rong rou ru rua ruan rui run ruo sa sai san sang sao se sei sen seng sha shai shan shang shao she "
    "shei shen sheng shi shou shu shua shuai shuan shuang shui shun shuo si song sou su suan sui sun suo "
    "ta tai tan tang tao te tei teng ti tian tiao tie ting tong tou tu tuan tui tun tunwa tuo wa wai wan "
    "wang wei wen weng wo wong wu xi xia xian xiang xiao xie xin xing xiong xiu xu xuan xue xun ya yai "
    "yan yang yao ye yi yin ying yo yong you yu yuan yue yun za zai zan zang zao ze zei zen zeng zha zhai "
    "zhan zhang zhao zhe zhei zhen zheng zhi zhong zhou zhu zhua zhuai zhuan zhuang zhui zhun zhuo zi "
    "zong zou zu zuan zui zun zuo "
).split())
CHECK_KINDS = (
    "source-terms", "format", "coverage", "default", "tone", "unattested", "archaic", "missing", "simplified",
    "family-target", "variant-guard",
    "reading", "cedict", "cedict-extra", "uncommon", "edge-particle", "opencc",
    "duplicate", "joined-key", "provenance",
)
TIER_FILES = ("gb2312.tsv", "big5.tsv", "jis.tsv", "ksx.tsv")
RARE_FILES = ("tgh.tsv", "big5-2.tsv", "core.tsv", "uro.tsv", "exta.tsv", "extb.tsv", "extc.tsv", "cns.tsv")
TIER_FILES += RARE_FILES
# At a word edge, these characters must retain a reading used when they are particles.
PARTICLE_READINGS = {"着": "zhe", "著": "zhe", "了": "le", "的": "de", "地": "de",
                     "得": "de", "都": "dou", "和": "he", "没": "mei", "还": "hai"}


def reference_cache() -> dict[str, pathlib.Path]:
    """Return where the pinned references are cached, whether or not they are present."""
    cns = TOOLS_CACHE / "cns11643-20260805"
    return {"unihan": TOOLS_CACHE / f"Unihan-{UNIHAN_VERSION}.zip",
            "cns-properties": cns / "Properties.zip", "cns-mappings": cns / "MapingTables.zip",
            "opencc": TOOLS_CACHE / "opencc-1.4.2" / "TSCharacters.txt"}


def unihan_archive(path: pathlib.Path | None) -> pathlib.Path:
    """Validate the pinned reference hash independently of Python's Unicode version."""
    if path is None:
        path = reference_cache()["unihan"]
        if not path.exists():
            path.parent.mkdir(parents=True, exist_ok=True)
            urllib.request.urlretrieve(UNIHAN_URL, path)
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    if digest != UNIHAN_SHA256:
        sys.exit(f"{path}: sha256 {digest}, expected Unihan {UNIHAN_VERSION}'s {UNIHAN_SHA256}")
    return path


def cedict_archive(path: pathlib.Path | None = None) -> pathlib.Path:
    """Return the cached CC-CEDICT archive, downloading it on first use."""
    if path is None:
        path = TOOLS_CACHE / CEDICT_CACHE_FILE
        if not path.exists():
            path.parent.mkdir(parents=True, exist_ok=True)
            urllib.request.urlretrieve(CEDICT_URL, path)
    if not zipfile.is_zipfile(path):
        raise ValueError(f"{path}: not a CC-CEDICT zip archive")
    return path


def opencc_archive(path: pathlib.Path | None = None) -> pathlib.Path:
    if path is None:
        path = reference_cache()["opencc"]
        if not path.exists():
            path.parent.mkdir(parents=True, exist_ok=True)
            with tempfile.NamedTemporaryFile(dir=path.parent, prefix=".TSCharacters-", delete=False) as temporary:
                staged = pathlib.Path(temporary.name)
            try:
                urllib.request.urlretrieve(OPENCC_URL, staged)
                digest = hashlib.sha256(staged.read_bytes()).hexdigest()
                if digest != OPENCC_SHA256:
                    raise ValueError(f"{staged}: sha256 {digest}, expected OpenCC 1.4.2's {OPENCC_SHA256}")
                staged.replace(path)
            finally:
                staged.unlink(missing_ok=True)
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    if digest != OPENCC_SHA256:
        raise ValueError(f"{path}: sha256 {digest}, expected OpenCC 1.4.2's {OPENCC_SHA256}")
    return path


def opencc_characters(path: pathlib.Path) -> dict[str, list[str]]:
    mappings = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        key, values = line.split("\t", 1)
        if len(key) == 1:
            mappings[key] = values.split()
    return mappings


def cns_archives(paths: tuple[pathlib.Path, pathlib.Path] | None = None) -> tuple[pathlib.Path, pathlib.Path]:
    if paths is None:
        paths = reference_cache()["cns-properties"], reference_cache()["cns-mappings"]
    for path in paths:
        expected = CNS_SHA256[path.name]
        if not path.exists():
            path.parent.mkdir(parents=True, exist_ok=True)
            with tempfile.NamedTemporaryFile(dir=path.parent, prefix=f".{path.stem}-", delete=False) as temporary:
                staged = pathlib.Path(temporary.name)
            try:
                urllib.request.urlretrieve(CNS_URL + path.name, staged)
                digest = hashlib.sha256(staged.read_bytes()).hexdigest()
                if digest != expected:
                    raise ValueError(f"{staged}: sha256 {digest}, expected {expected}")
                staged.replace(path)
            finally:
                staged.unlink(missing_ok=True)
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        if digest != expected:
            raise ValueError(f"{path}: sha256 {digest}, expected {expected}")
    return paths


def cns_pinyin(spelling: str) -> str:
    """Return a CNS spelling with a spacing caron after a vowel as the combining third tone.

    The combining caron replaces it only when the result is a tone-marked syllable."""
    if SPACING_CARON not in spelling:
        return spelling
    combined = unicodedata.normalize("NFC", re.sub(
        "([aeiou][\u0300-\u036f]*)" + SPACING_CARON, "\\1\u030c", unicodedata.normalize("NFD", spelling)))
    base = pinyin_base(combined)
    return combined if base and is_tone_marked_pinyin(combined, {base}, {combined}) else spelling


class CNSReadings(dict[str, list[str]]):
    """Admitted readings in phonetic-file order, with exact evidence for held tokens."""

    def __init__(self):
        super().__init__()
        self.evidence: dict[str, list[dict]] = defaultdict(list)
        self.held: dict[str, list[dict]] = defaultdict(list)
        self.rules: dict[str, dict] = {}
        self.rule_rows: list[dict] = []


def member_witness(path: pathlib.Path, member: str, content: bytes) -> dict:
    return {"archive": path.name, "archive_sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
            "member": member, "member_sha256": hashlib.sha256(content).hexdigest()}


def source_witness(member: dict, line: int, raw: str) -> dict:
    return {**member, "line": line, "raw": raw}


def cns_mou3_class(code: str, labels: list[str]) -> str:
    if any(label.startswith(CNS_MOU3_STANDARD_PREFIXES) for label in labels):
        return "keep"
    if code not in CNS_MOU3_QUARANTINE and labels and all(label in CNS_MOU3_IMPORTS for label in labels):
        return "exclude"
    return "quarantine"


def cns_readings(paths: tuple[pathlib.Path, pathlib.Path]) -> CNSReadings:
    properties, mappings = paths
    with zipfile.ZipFile(properties) as archive:
        pinyin_bytes = archive.read("CNS_pinyin_2.txt")
        pinyin_member = member_witness(properties, "CNS_pinyin_2.txt", pinyin_bytes)
        pinyin = {}
        for number, raw in enumerate(pinyin_bytes.decode().splitlines(), 1):
            zhuyin, spelling = raw.split("\t")[:2]
            pinyin[zhuyin] = cns_pinyin(spelling), source_witness(pinyin_member, number, raw)
        phonetic_bytes = archive.read("CNS_phonetic.txt")
        phonetic_member = member_witness(properties, "CNS_phonetic.txt", phonetic_bytes)
        phonetics = list(enumerate(phonetic_bytes.decode().splitlines(), 1))
        sources = defaultdict(list)
        mou3 = any(raw.split("\t")[1] == "ㄇㄡˇ" for _, raw in phonetics)
        if mou3:
            if phonetic_member["archive_sha256"] != CNS_MOU3_PIN:
                raise ValueError(f"{CNS_MOU3_RULE}: CNS properties pin requires a re-measured rule")
            source_bytes = archive.read("CNS_source.txt")
            source_member = member_witness(properties, "CNS_source.txt", source_bytes)
            for number, raw in enumerate(source_bytes.decode().splitlines(), 1):
                code, label = raw.split("\t", 1)
                sources[code].append(source_witness(source_member, number, raw))
    by_code = defaultdict(list)
    with zipfile.ZipFile(mappings) as archive:
        for member in archive.namelist():
            if not member.startswith("Unicode/CNS2UNICODE_") or not member.endswith(".txt"):
                continue
            content = archive.read(member)
            mapping_member = member_witness(mappings, member, content)
            for number, raw in enumerate(content.decode().splitlines(), 1):
                code, hex_point = raw.split("\t")[:2]
                point = int(hex_point, 16)
                if in_reference_ideograph_blocks(chr(point)):
                    by_code[code].append((chr(point), source_witness(mapping_member, number, raw)))
    result = CNSReadings()
    counts = Counter()
    for number, raw in phonetics:
        code, zhuyin = raw.split("\t")[:2]
        status = cns_mou3_class(code, [w["raw"].split("\t", 1)[1] for w in sources[code]]) if zhuyin == "ㄇㄡˇ" else "keep"
        if zhuyin == "ㄇㄡˇ":
            counts[status] += 1
        if zhuyin not in pinyin:
            continue
        spelling, witness = pinyin[zhuyin]
        admitted = admit_syllable(spelling) if status == "keep" else None
        evidence = {"cns": code, "reading": spelling, "status": status if status != "keep" or admitted else "held",
                    "phonetic": source_witness(phonetic_member, number, raw), "pinyin": witness}
        if zhuyin == "ㄇㄡˇ":
            evidence.update(rule=CNS_MOU3_RULE, sources=sources[code])
            result.rule_rows.append(evidence)
        for ch, mapping in by_code[code]:
            row = {**evidence, "mapping": mapping}
            result.evidence[ch].append(row)
            readings = result.setdefault(ch, [])
            if admitted and admitted not in readings:
                readings.append(admitted)
            elif not admitted:
                result.held[ch].append(row)
    if mou3:
        result.rules[CNS_MOU3_RULE] = {"properties_sha256": CNS_MOU3_PIN,
                                      "counts": dict(counts), "pinned_counts": CNS_MOU3_COUNTS}
    return result


def sole_quarantined_cns(ch: str, fields: dict, cns: dict) -> list[dict]:
    """Expose a quarantined mou3 when no admitted reading remains for the character."""
    if cns.get(ch) or any(admit_syllable(r) for field in READING_FIELDS
                          for r in field_readings(field, fields.get(field, {}).get(ch, ""))):
        return []
    return [row for row in getattr(cns, "held", {}).get(ch, ()) if row["status"] == "quarantine"]


def cedict_pinyin(token: str) -> str | None:
    """Return the toneless spelling of one numbered CC-CEDICT syllable."""
    plain = token.lower().replace("u:", "u").replace("ü", "u").replace("v", "u")
    plain = re.sub(r"[0-5]$", "", plain)
    return plain if plain and plain.isascii() and plain.isalpha() else None


def cedict_words(archive: pathlib.Path) -> tuple[str, dict[str, set[tuple[str, ...]]]]:
    """Index simplified and traditional spellings and their numbered-pinyin readings.

    Traditional spellings count because a row may keep a character that has no
    simplified mapping of its own (著急 for traditional text, where 着急 is the
    simplified spelling)."""
    words: dict[str, set[tuple[str, ...]]] = defaultdict(set)
    date_line = "date line unavailable"
    with zipfile.ZipFile(archive) as z:
        member = next((name for name in z.namelist() if pathlib.PurePosixPath(name).name == "cedict_ts.u8"), None)
        if member is None:
            raise ValueError(f"{archive}: missing cedict_ts.u8")
        for line in z.read(member).decode("utf-8").splitlines():
            if line.startswith("#! date=") or line.startswith("#. Date:"):
                date_line = line
                continue
            if not line or line.startswith("#"):
                continue
            match = re.match(r"^(\S+)\s+(\S+)\s+\[([^]]*)\]", line)
            if not match:
                continue
            traditional, simplified, reading_text = match.groups()
            syllables = tuple(cedict_pinyin(token) for token in reading_text.split())
            if syllables and all(syllables):
                words[simplified].add(syllables)
                words[traditional].add(syllables)
    return date_line, words


class UnihanFields(dict[str, dict[str, str]]):
    """Raw Unihan values and witnessed admission results for SMS definition groups."""

    def __init__(self, wanted):
        super().__init__((name, {}) for name in wanted)
        self.evidence: dict[str, list[dict]] = defaultdict(list)
        self.held: dict[str, list[dict]] = defaultdict(list)


def sms_tokens(value: str):
    """Yield raw Mandarin tokens by definition, holding malformed language separators."""
    for group, entry in enumerate(value.split(), 1):
        if entry.count("粵") != 1 or not all(entry.split("粵")):
            yield group, entry, None
            continue
        mandarin = entry.split("粵", 1)[0]
        for raw in mandarin.split(","):
            yield group, raw, admit_syllable(raw)


def unihan_fields(archive: pathlib.Path, *wanted: str) -> UnihanFields:
    """Map each selected Unihan field to its raw value by ideograph."""
    fields = UnihanFields(wanted)
    with zipfile.ZipFile(archive) as z:
        for member in z.namelist():
            if not member.startswith("Unihan_") or not member.endswith(".txt"):
                continue
            content = z.read(member)
            witness = member_witness(archive, member, content)
            for number, line in enumerate(content.decode("utf-8").splitlines(), 1):
                if not line or line.startswith("#"):
                    continue
                code, field, value = line.split("\t", 2)
                if field in fields:
                    ch = chr(int(code[2:], 16))
                    fields[field][ch] = value
                    if field == "kSMSZD2003Readings":
                        for group, raw, admitted in sms_tokens(value):
                            evidence = {"field": field, "group": group, "reading": raw,
                                        "status": "keep" if admitted else "held", "normalized": admitted,
                                        "witness": source_witness(witness, number, line)}
                            fields.evidence[ch].append(evidence)
                            if not admitted:
                                fields.held[ch].append(evidence)
    return fields


def toneless(reading: str) -> str:
    """Return the lowercase reading without combining tone or vowel marks."""
    plain = "".join(
        char for char in unicodedata.normalize("NFD", reading)
        if not unicodedata.combining(char)
    )
    return plain.lower()


def field_readings(field: str, value: str) -> list[str]:
    """Extract pinyin tokens from a Unihan reading-field value."""
    if field == "kMandarin":
        return [token for token in re.split(r"[\s,;，]+", value.strip()) if token]

    if field in {"kHanyuPinyin", "kXHC1983", "kTGHZ2013"}:
        readings = []
        for entry in re.split(r"[\s;]+", value.strip()):
            if not entry:
                continue
            pronunciation = entry.rsplit(":", 1)[-1]
            readings.extend(token for token in re.split(r"[,，]+", pronunciation) if token)
        return readings

    if field == "kHanyuPinlu":
        return re.findall(r"([^\s(),;，]+)\s*\(\d+\)", value)

    if field == "kSMSZD2003Readings":
        return list(dict.fromkeys(admitted for _, _, admitted in sms_tokens(value) if admitted))

    return []


def default_reading(ch: str, fields: dict[str, dict[str, str]]) -> str | None:
    """Return the first kMandarin reading or first kHanyuPinyin fallback."""
    for field in ("kMandarin", "kHanyuPinyin"):
        value = fields[field].get(ch)
        if value:
            readings = field_readings(field, value)
            if readings:
                reading = toneless(readings[0])
                if reading.isascii() and reading.isalpha():
                    return reading
    return None


def simplified_form(ch: str, fields: dict[str, dict[str, str]]) -> str | None:
    """Return the common simplified variant unless the character lists itself."""
    variants = [
        chr(int(value[2:], 16))
        for value in fields["kSimplifiedVariant"].get(ch, "").split()
    ]
    if not variants or ch in variants:
        return None
    return variants[0]


def in_ideograph_blocks(ch: str) -> bool:
    return any(lo <= ord(ch) <= hi for lo, hi in IDEOGRAPH_BLOCKS)


def in_reference_ideograph_blocks(ch: str) -> bool:
    return any(lo <= ord(ch) <= hi for lo, hi in REFERENCE_IDEOGRAPH_BLOCKS)


def is_unihan_ideograph(ch: str) -> bool:
    return foldgen.is_unified_han(ch, IDEOGRAPH_BLOCKS)


def authored_ideographs(directory: pathlib.Path) -> set[str]:
    """Read ideograph keys from authored TSV rows, ignoring comments and blanks."""
    if not directory.is_dir():
        return set()
    chars = set()
    for path in sorted(directory.glob("*.tsv")):
        if path.name == "words.tsv":
            continue
        for raw_line in path.read_text(encoding="utf-8").splitlines():
            line = raw_line.strip("\r\n")
            if not line.strip() or line.lstrip().startswith("#"):
                continue
            ch = line.split("\t", 1)[0]
            if len(ch) == 1 and is_unihan_ideograph(ch):
                chars.add(ch)
    return chars


def runtime_dropped_entries(
    fields: dict[str, dict[str, str]],
    excluded: set[str],
) -> tuple[int, int]:
    """Count Unihan entries inside IDEOGRAPH_BLOCKS skipped by runtime category."""
    dropped_keys = sum(
        1
        for ch in set(fields["kMandarin"]) | set(fields["kHanyuPinyin"]) | set(fields["kSimplifiedVariant"])
        if ch not in excluded
        and in_ideograph_blocks(ch)
        and unicodedata.category(ch) != "Lo"
        and (default_reading(ch, fields) or simplified_form(ch, fields))
    )
    dropped_targets = sum(
        1
        for ch in fields["kSimplifiedVariant"]
        if ch not in excluded
        and is_unihan_ideograph(ch)
        and (simple := simplified_form(ch, fields))
        and in_ideograph_blocks(simple)
        and unicodedata.category(simple) != "Lo"
    )
    return dropped_keys, dropped_targets


def generate(
    unihan_path: pathlib.Path | None,
    authored_dir: pathlib.Path,
    out_dir: pathlib.Path,
    *,
    allow_dropped: bool = False,
) -> None:
    """Generate pinned mappings for ideographs assigned by Python's Unicode data."""
    archive = unihan_archive(unihan_path)
    fields = unihan_fields(
        archive, "kMandarin", "kHanyuPinyin", "kSimplifiedVariant",
    )
    excluded = authored_ideographs(authored_dir)
    dropped_keys, dropped_targets = runtime_dropped_entries(fields, excluded)
    if dropped_keys or dropped_targets:
        parts = []
        if dropped_keys:
            parts.append(f"{dropped_keys} ideograph key(s)")
        if dropped_targets:
            parts.append(f"{dropped_targets} simplified target(s)")
        detail = (
            f"Unihan {UNIHAN_VERSION} has {' and '.join(parts)} in IDEOGRAPH_BLOCKS "
            f"skipped by Python Unicode {unicodedata.unidata_version} (category != Lo)"
        )
        if not allow_dropped:
            sys.exit(f"{detail}; rerun with --allow-runtime-drops to write filtered tables anyway")
        print(f"warning: {detail}", file=sys.stderr)
    chars = [
        chr(cp)
        for lo, hi in IDEOGRAPH_BLOCKS
        for cp in range(lo, hi + 1)
        if unicodedata.category(chr(cp)) == "Lo"
    ]

    readings: dict[str, list[str]] = defaultdict(list)
    simplified: dict[str, list[str]] = defaultdict(list)
    for ch in chars:
        if ch in excluded:
            continue
        if reading := default_reading(ch, fields):
            readings[reading].append(ch)
        if (simple := simplified_form(ch, fields)) and is_unihan_ideograph(simple):
            simplified[simple].append(ch)

    out_dir.mkdir(parents=True, exist_ok=True)
    header = (
        f"# Generated by tools/fold-han-data.py from Unihan {UNIHAN_VERSION}.\n"
        f"# Source: {UNIHAN_URL}\n"
        f"# SHA-256: {UNIHAN_SHA256}\n"
        f"# Python Unicode data: {unicodedata.unidata_version}.\n"
        "# Unicode License v3: see UNICODE-LICENSE.txt.\n"
        + "# references: " + json.dumps({"unihan": {"source": UNIHAN_URL, "revision": UNIHAN_VERSION,
                                                "sha256": UNIHAN_SHA256}}, sort_keys=True, separators=(",", ":")) + "\n"
    )
    with (out_dir / "han_pinyin.tsv").open("w", encoding="utf-8", newline="\n") as stream:
        stream.write(header + "# toneless pinyin<TAB>ideographs with that default reading\n")
        for reading in sorted(readings):
            stream.write(f"{reading}\t{''.join(readings[reading])}\n")
    with (out_dir / "han_simplified.tsv").open("w", encoding="utf-8", newline="\n") as stream:
        stream.write(header + "# simplified<TAB>ideographs folded onto it\n")
        for simple in sorted(simplified):
            stream.write(f"{simple}\t{''.join(simplified[simple])}\n")


# The essential tier follows the four codecs in order, retaining each
# ideograph only in the earliest set that contains it.
def is_ideograph(ch: str) -> bool:
    cp = ord(ch)
    return (0x3400 <= cp <= 0x4DBF or 0x4E00 <= cp <= 0x9FFF) and unicodedata.category(ch) == "Lo"


def _decode(raw: bytes, codec: str) -> str | None:
    try:
        ch = raw.decode(codec)
    except UnicodeDecodeError:
        return None
    return ch if len(ch) == 1 and is_ideograph(ch) else None


def gb2312(level: int | None = None) -> list[str]:
    """GB2312 rows 16-55 (level 1, in pinyin order) and 56-87 (level 2)."""
    rows = {1: range(16, 56), 2: range(56, 88), None: range(16, 88)}[level]
    return [c for r in rows for k in range(1, 95) if (c := _decode(bytes([0xA0 + r, 0xA0 + k]), "gb2312"))]


def big5_level1() -> list[str]:
    out = []
    for code in range(0xA440, 0xC67F):
        if 0x40 <= code & 0xFF <= 0x7E or 0xA1 <= code & 0xFF <= 0xFE:
            if c := _decode(code.to_bytes(2, "big"), "big5"):
                out.append(c)
    return out


def big5_level2() -> list[str]:
    return [ch for code in range(0xC940, 0xF9D6)
            if (0x40 <= code & 0xFF <= 0x7E or 0xA1 <= code & 0xFF <= 0xFE)
            if (ch := _decode(code.to_bytes(2, "big"), "big5"))]


def jis_x0208() -> list[str]:
    return [c for r in range(16, 85) for k in range(1, 95) if (c := _decode(bytes([0xA0 + r, 0xA0 + k]), "euc_jp"))]


def ks_x1001() -> list[str]:
    return [c for r in range(0xCA, 0xFE) for k in range(0xA1, 0xFF) if (c := _decode(bytes([r, k]), "euc_kr"))]


class HanTiers(dict[str, list[str]]):
    """Build-supported D3 membership with withheld candidates and its UCD version."""

    def __init__(self, selected):
        super().__init__((tier, [ch for ch in members if is_unihan_ideograph(ch)]) for tier, members in selected.items())
        self.withheld = {tier: [ch for ch in members if not is_unihan_ideograph(ch)] for tier, members in selected.items()}
        self.unicode_version = unicodedata.unidata_version


def tiers(fields: dict[str, dict[str, str]] | None = None,
          cns: dict[str, list[str]] | None = None) -> HanTiers:
    """Return D3 selection intersected with unified output ranges and runtime category Lo."""
    return HanTiers(tier_selection(fields, cns))


def tier_selection(fields: dict[str, dict[str, str]] | None = None,
                   cns: dict[str, list[str]] | None = None) -> dict[str, list[str]]:
    """Return D3 source selection before runtime assignment filters output."""
    if fields is None:
        fields = unihan_fields(unihan_archive(None), "kTGH", "kUnihanCore2020",
                               *READING_FIELDS, *VARIANT_FIELDS, "kZVariant")
    if cns is None:
        cns = cns_readings(cns_archives())
    seen: set[str] = set()
    result = {}
    data = {ch for name in (*READING_FIELDS, *VARIANT_FIELDS, "kZVariant")
            for ch in fields.get(name, {}) if in_ideograph_blocks(ch)}
    reverse = {ch for ch, value in fields.get("kTraditionalVariant", {}).items()
               if ord(ch) >= 0x10000 and in_ideograph_blocks(ch) and any(ord(v) < 0x10000 for v in variant_codes(value))}
    eligible = data | reverse
    ordered = (("gb2312", gb2312()), ("big5", big5_level1()), ("jis", jis_x0208()),
               ("ksx", ks_x1001()), ("tgh", sorted(ch for ch in fields.get("kTGH", {}) if in_ideograph_blocks(ch))),
               ("big5-2", [ch for ch in big5_level2() if ch in data]),
               ("core", sorted(set(fields.get("kUnihanCore2020", {})) & eligible)),
               ("uro", sorted(ch for ch in eligible if 0x4E00 <= ord(ch) <= 0x9FFF)),
               ("exta", sorted(ch for ch in eligible if 0x3400 <= ord(ch) <= 0x4DBF)),
               ("extb", sorted(ch for ch in eligible if 0x20000 <= ord(ch) <= 0x2A6DF)),
               ("extc", sorted(ch for ch in eligible if ord(ch) >= 0x2A700)),
               ("cns", sorted(ch for ch in cns if ch not in eligible and in_ideograph_blocks(ch))))
    for name, chars in ordered:
        new = []
        for c in chars:
            if c not in seen:
                seen.add(c)
                new.append(c)
        result[name] = new
    return result


def variant_codes(value: str) -> list[str]:
    return [chr(int(match, 16)) for match in re.findall(r"U\+([0-9A-Fa-f]+)", value)]


def pinyin_base(reading: str) -> str | None:
    """Return the ASCII toneless spelling when a value contains pinyin letters."""
    letters = []
    for char in unicodedata.normalize("NFD", reading.lower()):
        if "a" <= char <= "z":
            letters.append(char)
        elif unicodedata.combining(char) and char in TONE_MARKS | {DIACRITIC, PINYIN_CIRCUMFLEX}:
            continue
        else:
            return None
    base = "".join(letters)
    return base if base and base.isascii() and base.isalpha() else None


def pinyin_inventory(fields: dict[str, dict[str, str]]) -> set[str]:
    """Return the pinned Unihan syllable bases plus the admitted CNS exceptions."""
    return set(MANDARIN_SYLLABLES)


def admit_syllable(reading: str) -> str | None:
    """Admit one NFC Mandarin syllable without inferring a corrected spelling."""
    normalized = unicodedata.normalize("NFC", reading)
    return normalized if is_tone_marked_pinyin(normalized, MANDARIN_SYLLABLES, {normalized}) else None


def expected_tone_position(letters: str) -> int | None:
    """Return the position where standard pinyin writes its tone mark."""
    if "a" in letters:
        return letters.index("a")
    if "e" in letters:
        return letters.index("e")
    if "ou" in letters:
        return letters.index("o")
    vowels = [index for index, char in enumerate(letters) if char in "iou"]
    if vowels:
        return vowels[-1]
    if letters in {"m", "n"}:
        return 0
    return None


def is_tone_marked_pinyin(
    reading: str,
    inventory: set[str],
    special_spellings: set[str],
) -> bool:
    """Check tone placement and membership in the admitted Mandarin inventory."""
    if not reading or reading != reading.lower():
        return False
    letters = []
    tone_positions = []
    last_letter = None
    for char in unicodedata.normalize("NFD", reading):
        if "a" <= char <= "z":
            letters.append(char)
            last_letter = len(letters) - 1
        elif unicodedata.combining(char):
            if last_letter is None:
                return False
            if char in TONE_MARKS:
                tone_positions.append(last_letter)
            elif char == DIACRITIC and letters[last_letter] == "u":
                continue
            elif char == PINYIN_CIRCUMFLEX and letters[last_letter] == "e":
                continue
            else:
                return False
        else:
            return False

    base = "".join(letters)
    if base not in inventory | {"pia", "yai", "nui", "sei", "gue"}:
        return False
    if not tone_positions:
        return expected_tone_position(base) is not None or base in {"hm", "hng", "ng", "r"}
    expected = expected_tone_position(base)
    if expected is None:
        return len(tone_positions) == 1 and unicodedata.normalize("NFC", reading) in special_spellings
    return len(tone_positions) == 1 and tone_positions[0] == expected


def read_reviewed(path: pathlib.Path) -> set[tuple[str, str, str, str]]:
    """Load exact finding keys from a reviewed-disagreements TSV."""
    reviewed = set()
    for row_number, raw_line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if not raw_line.strip() or raw_line.lstrip().startswith("#"):
            continue
        fields = raw_line.split("\t")
        if len(fields) != 5:
            raise ValueError(f"{path}:{row_number}: expected five reviewed columns")
        reviewed.add((fields[0], fields[1], fields[2], fields[3]))
    return reviewed


def finding_key(finding: tuple[str, str, str, str, str, str]) -> tuple[str, str, str, str]:
    """Return the exact fields a reviewed row must match to suppress a finding."""
    return finding[2], finding[3], finding[4], finding[5]


def clean_tsv(value: str) -> str:
    return value.replace("\t", "\\t").replace("\r", "\\r").replace("\n", "\\n")


def word_character_data(authored_dir: pathlib.Path) -> tuple[dict[str, list[str]], dict[str, str]]:
    """Read authored readings and simplified mappings, then Unihan defaults."""
    readings: dict[str, list[str]] = {}
    simplified: dict[str, str] = {}
    pinyin_path = DEFAULT_UNIHAN_DIR / "han_pinyin.tsv"
    for line in pinyin_path.read_text(encoding="utf-8").splitlines():
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        pinyin, characters = line.split("\t", 1)
        for ch in characters:
            readings.setdefault(ch, [toneless(pinyin)])

    simple_path = DEFAULT_UNIHAN_DIR / "han_simplified.tsv"
    for line in simple_path.read_text(encoding="utf-8").splitlines():
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        simple, characters = line.split("\t", 1)
        for ch in characters:
            simplified[ch] = simple

    for path in sorted(authored_dir.glob("*.tsv")):
        if path.name == "words.tsv":
            continue
        for line in path.read_text(encoding="utf-8").splitlines():
            if not line.strip() or line.lstrip().startswith("#"):
                continue
            columns = line.split("\t")
            if len(columns) != 3 or len(columns[0]) != 1:
                continue
            ch, reading_text, simple = columns
            readings[ch] = [] if reading_text == "-" else [toneless(reading) for reading in reading_text.split()]
            if simple:
                simplified[ch] = simple
    return readings, simplified


def terminal_simplified(ch: str, mappings: dict[str, str]) -> str:
    seen = set()
    while ch in mappings and ch not in seen:
        seen.add(ch)
        ch = mappings[ch]
    return ch


def check_words(
    path: pathlib.Path,
    authored_dir: pathlib.Path,
    cedict: dict[str, set[tuple[str, ...]]],
    inventory: set[str],
    special_spellings: set[str],
    reviewed: set[tuple[str, str, str, str]],
) -> tuple[list[tuple[str, str, str, str, str, str]], Counter]:
    """Check Han word readings against character data and CC-CEDICT."""
    readings, simplified = word_character_data(authored_dir)
    findings: list[tuple[str, str, str, str, str, str]] = []
    first_occurrence: dict[str, int] = {}
    key_readings: dict[str, set[tuple[str, ...]]] = defaultdict(set)
    key_first: dict[str, tuple[str, int]] = {}
    joined_sources: dict[str, list[tuple[str, str]]] = defaultdict(list)
    authored_sources = authored_ideographs(authored_dir)
    for source in simplified:
        key = terminal_simplified(source, simplified)
        if source in authored_sources and source != key and readings.get(source):
            joined_sources[key].append((source, readings[source][0]))

    def add(row: int, word: str, kind: str, ours: str, reference: str) -> None:
        findings.append((str(path), str(row), word or "-", kind, ours, reference))

    for row_number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        columns = line.split("\t")
        word = columns[0] if columns else ""
        if len(columns) not in (2, 3):
            add(row_number, word, "format", f"columns={len(columns)}", "2 or 3 columns")
            continue

        valid_word = bool(word) and all(is_unihan_ideograph(ch) for ch in word)
        if not valid_word:
            add(row_number, word, "format", word or "-", "one or more CJK ideographs")
        else:
            previous = first_occurrence.get(word)
            if previous is not None:
                add(row_number, word, "format", word, f"first listed at {path}:{previous}")
            else:
                first_occurrence[word] = row_number

        references = cedict.get(word)
        reading_fields = columns[1:]
        if valid_word:
            for position, index in (("first", 0), ("last", -1)):
                particle = PARTICLE_READINGS.get(word[index])
                if particle and not any(
                    len(syllables := reading.split()) == len(word)
                    and pinyin_base(syllables[index]) == particle
                    for reading in reading_fields
                ):
                    add(row_number, word, "edge-particle", " / ".join(reading_fields),
                        f"{position}:{word[index]} {particle}")
        normalized_readings = [" ".join(unicodedata.normalize("NFC", field).split())
                               for field in reading_fields]
        if valid_word:
            key = "".join(terminal_simplified(ch, simplified) for ch in word)
            current = {tuple(pinyin_base(part) for part in field.split()) for field in reading_fields}
            prior = key_readings[key]
            if key in key_first and current <= prior:
                earlier_word, earlier_row = key_first[key]
                add(row_number, word, "duplicate", word, f"{earlier_word} at {path}:{earlier_row}")
            key_first.setdefault(key, (word, row_number))
            prior.update(current)
            joined_reported: set[tuple[str, str]] = set()
            for position, folded in enumerate(key):
                for source, first_reading in joined_sources[folded]:
                    if (source, first_reading) in joined_reported:
                        continue
                    if first_reading in readings.get(folded, []):
                        continue
                    if any(len(parts := field.split()) == len(word)
                           and pinyin_base(parts[position]) == first_reading for field in reading_fields):
                        continue
                    add(row_number, word, "joined-key", " / ".join(reading_fields),
                        f"{source}={first_reading}")
                    joined_reported.add((source, first_reading))
        if len(normalized_readings) == 2 and normalized_readings[0] == normalized_readings[1]:
            add(row_number, word, "format", reading_fields[1], "a distinct second reading")

        has_valid_reading = False
        for reading_text in reading_fields:
            syllables = reading_text.split()
            if not syllables:
                add(row_number, word, "format", reading_text or "-", "tone-marked pinyin syllables")
            elif valid_word and len(syllables) != len(word):
                add(row_number, word, "format", f"{len(syllables)} syllables", f"{len(word)} syllables")

            valid_pinyin = []
            for syllable in syllables:
                valid = is_tone_marked_pinyin(syllable, inventory, special_spellings)
                if not valid:
                    add(row_number, word, "format", syllable, "tone-marked Mandarin syllable")
                valid_pinyin.append(pinyin_base(syllable) if valid else None)

            if not valid_word or len(syllables) != len(word) or any(base is None for base in valid_pinyin):
                continue
            has_valid_reading = True

            for ch, syllable, base in zip(word, syllables, valid_pinyin):
                available = readings.get(ch, [])
                if base not in available:
                    add(row_number, word, "reading", syllable, " ".join(available) or "-")

            if references and tuple(valid_pinyin) not in references:
                alternatives = sorted(" ".join(reading) for reading in references)
                add(row_number, word, "cedict", reading_text, "; ".join(alternatives))

        if has_valid_reading and references:
            authored = {tuple(pinyin_base(syllable) for syllable in field.split())
                        for field in reading_fields}
            for reference in sorted(references - authored):
                add(row_number, word, "cedict-extra", "; ".join(reading_fields), " ".join(reference))

        if has_valid_reading and not references:
            add(row_number, word, "uncommon", reading_fields[0], "-")

    unsuppressed = [finding for finding in findings if finding_key(finding) not in reviewed]
    counts = Counter(finding[3] for finding in unsuppressed)
    return unsuppressed, counts


def prediction_logs(directory: pathlib.Path, tier: str) -> list[pathlib.Path]:
    """Select batches by the longest matching tier name (big5-2 precedes big5)."""
    names = sorted((path.removesuffix(".tsv") for path in TIER_FILES), key=len, reverse=True)
    return sorted(path for path in directory.glob("*.tsv")
                  if not path.name.endswith("-gaps.tsv")
                  and next((name for name in names if path.stem.startswith(name + "-")), None) == tier)


def check(files: list[pathlib.Path], reviewed_file: pathlib.Path, words_file: pathlib.Path | None = None,
          authored_dir: pathlib.Path = DEFAULT_AUTHORED_DIR,
          opencc_path: pathlib.Path | None = None,
          provenance_dir: pathlib.Path | None = None,
          predictions_dir: pathlib.Path | None = None) -> int:
    opencc = (opencc_characters(opencc_archive(opencc_path))
              if any(path.name in TIER_FILES for path in files) else {})
    archive = unihan_archive(None)
    fields = unihan_fields(archive, *READING_FIELDS, *VARIANT_FIELDS, "kZVariant",
                           "kSemanticVariant", "kSpecializedSemanticVariant", "kTGH", "kUnihanCore2020")
    cns = cns_readings(cns_archives())
    inventory = pinyin_inventory(fields)
    reviewed = read_reviewed(reviewed_file)
    generated_tiers = tiers(fields, cns)
    essential = set()
    for name in TIER_FILES[:4]:
        path = authored_dir / name
        if path.is_file():
            essential.update(line.split("\t", 1)[0] for line in path.read_text(encoding="utf-8").splitlines()
                             if line and not line.lstrip().startswith("#"))
    authored = authored_ideographs(authored_dir)
    findings: list[tuple[str, str, str, str, str, str]] = []
    information: list[tuple[str, str, str, str, str, str]] = []
    first_occurrence: dict[str, tuple[str, int]] = {}

    def add(path: pathlib.Path, row: int | str, ch: str, kind: str, ours: str, reference: str) -> None:
        findings.append((str(path), str(row), ch, kind, ours, reference))

    for path in files:
        try:
            lines = path.read_text(encoding="utf-8").splitlines()
        except OSError as exc:
            print(f"{path}: {exc}", file=sys.stderr)
            return 2

        listed: set[str] = set()
        per_file_start = len(findings)
        audit_context = None
        has_provenance = any(line == "# schema: fold-han-provenance/1" for line in lines)
        if has_provenance or path.name in RARE_FILES:
            if "fold_han_rare" not in sys.modules:
                spec = importlib.util.spec_from_file_location("fold_han_rare", ROOT / "tools" / "fold-han-rare.py")
                rare = importlib.util.module_from_spec(spec)
                sys.modules[spec.name] = rare
                spec.loader.exec_module(rare)
            rare = sys.modules["fold_han_rare"]
            provenance = (provenance_dir or ROOT / "tools" / "fold-han-provenance") / path.name
            prediction_root = predictions_dir or ROOT / "tools" / "fold-han-predictions"
            prediction_paths = prediction_logs(prediction_root, path.stem)
            try:
                predictions = rare.read_predictions(prediction_paths)
                references = rare.References(fields, cns, opencc, rare.shipped_pins())
                prior_authored = rare.authored_before(authored_dir, path.stem)
                audit_context = references, prior_authored
                findings.extend(rare.check_provenance(path, provenance, references, predictions, prior_authored))
            except (OSError, ValueError, TypeError, KeyError) as exc:
                add(path, "-", "-", "provenance", "invalid predictions", str(exc))
        for row_number, line in enumerate(lines, 1):
            if not line.strip() or line.lstrip().startswith("#"):
                continue
            columns = line.split("\t")
            raw_ch = columns[0] if columns else ""
            display_ch = raw_ch if raw_ch else "-"
            valid_ch = len(raw_ch) == 1 and is_unihan_ideograph(raw_ch)

            if len(columns) != 3:
                add(path, row_number, display_ch, "format", f"columns={len(columns)}", "3 columns")
            if not valid_ch:
                add(path, row_number, display_ch, "format", raw_ch or "-", "one CJK ideograph")
            else:
                listed.add(raw_ch)
                previous = first_occurrence.get(raw_ch)
                if previous is not None:
                    add(
                        path, row_number, raw_ch, "format", raw_ch,
                        f"first listed at {previous[0]}:{previous[1]}",
                    )
                else:
                    first_occurrence[raw_ch] = (str(path), row_number)

            if len(columns) != 3 or not valid_ch:
                continue

            reading_text, simplified_text = columns[1], columns[2]
            if path.name in TIER_FILES:
                opencc_values = opencc.get(raw_ch)
                our_simple = simplified_text if simplified_text not in {"", "-"} else raw_ch
                if opencc_values and our_simple != opencc_values[0]:
                    add(path, row_number, raw_ch, "opencc", our_simple, "/".join(opencc_values))
                candidates = set(variant_codes(fields.get("kSimplifiedVariant", {}).get(raw_ch, "")))
                candidates.update(variant_codes(fields.get("kZVariant", {}).get(raw_ch, "")))
                candidates.update(opencc_values or ())
                candidates.discard(raw_ch)
                if not has_provenance and any(ord(target) >= 0x10000 for target in candidates):
                    bmp = (simplified_text if simplified_text and ord(simplified_text) < 0x10000 else None)
                    bmp = bmp or next((v for v in opencc_values or () if v != raw_ch and ord(v) < 0x10000), None)
                    target = bmp or next((v for v in sorted(candidates) if v in fields.get("kTGH", {})), None)
                    if simplified_text != (target or ""):
                        add(path, row_number, raw_ch, "family-target", simplified_text or "-", target or "-")
                if not has_provenance and path.name in RARE_FILES and simplified_text:
                    direct = candidates | set(variant_codes(fields.get("kTraditionalVariant", {}).get(raw_ch, "")))
                    if raw_ch in variant_codes(fields.get("kTraditionalVariant", {}).get(simplified_text, "")):
                        direct.add(simplified_text)
                    partial = set().union(*(set(variant_codes(fields.get(field, {}).get(raw_ch, "")))
                                            for field in ("kSemanticVariant", "kSpecializedSemanticVariant")))
                    if simplified_text in partial and simplified_text not in direct:
                        def bases(ch: str) -> set[str]:
                            return ({toneless(r) for field in READING_FIELDS
                                     for r in field_readings(field, fields[field].get(ch, ""))}
                                    | {toneless(r) for r in cns.get(ch, ())})
                        valid = (raw_ch not in essential and raw_ch not in fields.get("kTGH", {})
                                 and (simplified_text in authored or simplified_text in fields.get("kTGH", {}))
                                 and bool(bases(raw_ch) & bases(simplified_text))
                                 and len(partial) == 1)
                        if not valid:
                            add(path, row_number, raw_ch, "variant-guard", simplified_text, "guard failed")
            readings = [] if reading_text in {"", "-"} else reading_text.split()
            if reading_text == "":
                add(path, row_number, raw_ch, "format", "", "tone-marked readings or -")
            if reading_text not in {"", "-"} and not readings:
                add(path, row_number, raw_ch, "format", reading_text, "tone-marked readings or -")

            family = {raw_ch} | {
                chr(int(code[2:], 16))
                for field in VARIANT_FIELDS
                for code in fields[field].get(raw_ch, "").split()
            }
            attested_by_base: dict[str, set[str]] = defaultdict(set)
            for member in family:
                for field in ATTESTING_FIELDS:
                    for reading in field_readings(field, fields[field].get(member, "")):
                        attested_by_base[toneless(reading)].add(unicodedata.normalize("NFC", reading))
                for reading in cns.get(member, ()):
                    attested_by_base[toneless(reading)].add(unicodedata.normalize("NFC", reading))
            attested_spellings = {form for forms in attested_by_base.values() for form in forms}

            for held in sole_quarantined_cns(raw_ch, fields, cns):
                key = (raw_ch, "provenance", held["reading"], "quarantined cns-mou3/1 reading")
                if not any(finding_key(f) == key for f in findings[per_file_start:]):
                    add(path, row_number, *key)

            seen_readings = set()
            for reading in readings:
                normalized = unicodedata.normalize("NFC", reading)
                if not is_tone_marked_pinyin(reading, inventory, attested_spellings):
                    add(path, row_number, raw_ch, "format", reading, "tone-marked Mandarin syllable")
                if normalized in seen_readings:
                    add(path, row_number, raw_ch, "format", reading, "reading listed once")
                seen_readings.add(normalized)
                attested = sorted(attested_by_base.get(toneless(reading), set()))
                if normalized not in attested:
                    add(path, row_number, raw_ch, "tone", reading, " ".join(attested) if attested else "-")

            if simplified_text and not (
                len(simplified_text) == 1
                and simplified_text != raw_ch
                and is_unihan_ideograph(simplified_text)
            ):
                add(path, row_number, raw_ch, "format", simplified_text, "one other CJK ideograph or empty")

            mandarin_values = field_readings("kMandarin", fields["kMandarin"].get(raw_ch, ""))
            mandarin = mandarin_values[0] if mandarin_values else None
            our_first = readings[0] if readings else None
            ours_base = toneless(our_first) if our_first else None
            reference_base = toneless(mandarin) if mandarin else None
            if not has_provenance and mandarin and ours_base != reference_base:
                add(path, row_number, raw_ch, "default", our_first or "-", mandarin)

            # A reading is often recorded only under the character's simplified
            # or traditional counterpart, so those count as attestation too.
            def readings_in(field_names: tuple[str, ...]) -> set[str]:
                return {
                    toneless(reading)
                    for member in family
                    for field in field_names
                    for reading in field_readings(field, fields[field].get(member, ""))
                }

            attested = readings_in(ATTESTING_FIELDS) | {toneless(r) for member in family for r in cns.get(member, ())}
            current = readings_in(CURRENT_FIELDS)
            our_by_base = {}
            for reading in readings:
                base = toneless(reading)
                if base:
                    our_by_base.setdefault(base, reading)
            for base, reading in our_by_base.items():
                if base not in attested:
                    add(path, row_number, raw_ch, "unattested", reading, "-")
                elif (not has_provenance and base in readings_in(READING_FIELDS)
                      and base not in current and reading != readings[0]):
                    add(path, row_number, raw_ch, "archaic", reading, "kHanyuPinyin only")

            authored_bases = set(our_by_base)
            modern_values: dict[str, dict[str, list[str]]] = defaultdict(dict)
            for field in MODERN_DICTIONARY_FIELDS:
                matching_by_base: dict[str, list[str]] = defaultdict(list)
                for reading in field_readings(field, fields[field].get(raw_ch, "")):
                    matching_by_base[toneless(reading)].append(reading)
                for base, values in matching_by_base.items():
                    modern_values[base][field] = list(dict.fromkeys(values))
            for base, sources in modern_values.items():
                if base in authored_bases:
                    continue
                reference = ";".join(
                    f"{field}={','.join(values)}"
                    for field, values in sources.items()
                )
                add(path, row_number, raw_ch, "missing", reading_text or "-", reference)

            expected_simple = simplified_form(raw_ch, fields) or ""
            if not has_provenance and simplified_text != expected_simple:
                add(path, row_number, raw_ch, "simplified", simplified_text or "-", expected_simple or "-")

        stem = path.stem
        if stem in generated_tiers and any(line.strip() == "# complete" for line in lines):
            tier_order = generated_tiers[stem]
            tier_members = set(tier_order)
            for missing_ch in tier_order:
                if missing_ch not in listed:
                    add(path, "-", missing_ch, "coverage", "-", "required by tier")
            for extra_ch in sorted(listed - tier_members):
                add(path, "-", extra_ch, "coverage", "listed", "not in tier")

        unsuppressed = [
            finding for finding in findings[per_file_start:]
            if finding[3] == "source-terms" or finding_key(finding) not in reviewed
        ]
        if audit_context is not None and unsuppressed:
            try:
                blocking = rare.blocking_findings(unsuppressed, *audit_context)
                blocking_set = set(blocking)
                information.extend(f for f in unsuppressed if f not in blocking_set)
                unsuppressed = blocking
            except (OSError, ValueError, TypeError, KeyError) as exc:
                unsuppressed.append((str(path), "-", "-", "provenance", "invalid classification", str(exc)))
        findings[per_file_start:] = unsuppressed
        counts = Counter(finding[3] for finding in unsuppressed)
        print(
            f"{path}: " + " ".join(f"{kind}={counts[kind]}" for kind in CHECK_KINDS),
            file=sys.stderr,
        )

    unsuppressed = [
        finding for finding in findings
        if finding[3] == "source-terms" or finding_key(finding) not in reviewed
    ]
    if words_file is not None:
        date_line, cedict = cedict_words(cedict_archive())
        special_spellings = {
            unicodedata.normalize("NFC", reading)
            for field in READING_FIELDS
            for value in fields[field].values()
            for reading in field_readings(field, value)
        }
        word_findings, word_counts = check_words(
            words_file, authored_dir, cedict, inventory, special_spellings, reviewed,
        )
        unsuppressed.extend(word_findings)
        print(
            f"{words_file}: " + " ".join(f"{kind}={word_counts[kind]}" for kind in CHECK_KINDS)
            + f"; CC-CEDICT {date_line}",
            file=sys.stderr,
        )
    for finding in information:
        print("# informational: " + "\t".join(clean_tsv(value) for value in finding))
    for finding in unsuppressed:
        print("\t".join(clean_tsv(value) for value in finding))
    return 1 if unsuppressed else 0


def parse_args(argv: list[str]) -> argparse.Namespace:
    if not argv or argv[0] not in {"generate", "check"}:
        argv = ["generate", *argv]

    parser = argparse.ArgumentParser(description="Generate and check the Han search-fold data.")
    commands = parser.add_subparsers(dest="command", required=True)

    generate_parser = commands.add_parser("generate", help=f"generate mappings from Unihan {UNIHAN_VERSION}")
    generate_parser.add_argument("--unihan", type=pathlib.Path, help="Unihan.zip to read instead of the cached archive")
    generate_parser.add_argument("--authored", type=pathlib.Path, default=DEFAULT_AUTHORED_DIR,
                                 help="directory whose TSV ideographs are excluded")
    generate_parser.add_argument(
        "--allow-runtime-drops",
        action="store_true",
        help="write filtered tables even when the running Python Unicode database omits pinned Unihan entries",
    )
    generate_parser.add_argument("out_dir", nargs="?", type=pathlib.Path, default=DEFAULT_UNIHAN_DIR,
                                 help="output directory (default: src/search/fold/unihan)")

    check_parser = commands.add_parser("check", help="check authored readings, variants, and words")
    check_parser.add_argument("--authored", type=pathlib.Path, default=DEFAULT_AUTHORED_DIR,
                              help="directory scanned when no FILE arguments are given")
    check_parser.add_argument("--reviewed", type=pathlib.Path, default=DEFAULT_REVIEWED_FILE,
                              help="reviewed-disagreements TSV")
    check_parser.add_argument("--words", type=pathlib.Path,
                              help="word readings TSV (default: words.tsv in the authored directory)")
    check_parser.add_argument("--opencc", type=pathlib.Path,
                              help="OpenCC TSCharacters.txt instead of the cached reference")
    check_parser.add_argument("--provenance", type=pathlib.Path,
                              help="directory of per-tier provenance TSVs; required for marked tables")
    check_parser.add_argument("--predictions", type=pathlib.Path,
                              help="directory of prediction logs (default: tools/fold-han-predictions)")
    check_parser.add_argument("files", nargs="*", type=pathlib.Path,
                              help="specific files to check; these replace the directory scan")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(list(sys.argv[1:] if argv is None else argv))
    if args.command == "generate":
        generate(args.unihan, args.authored, args.out_dir, allow_dropped=args.allow_runtime_drops)
        return 0

    files = args.files
    if not files:
        required = [args.authored / name for name in TIER_FILES[:4]]
        missing = [path for path in required if not path.is_file()]
        if missing:
            for path in missing:
                print(f"{path}: required authored Han tier file is missing", file=sys.stderr)
            return 2
        files = required + [args.authored / name for name in RARE_FILES if (args.authored / name).is_file()]
    try:
        options = {}
        if args.provenance is not None or args.predictions is not None:
            options = {"provenance_dir": args.provenance, "predictions_dir": args.predictions}
        return check(files, args.reviewed, args.words or args.authored / "words.tsv", args.authored,
                     args.opencc, **options)
    except (OSError, ValueError) as exc:
        print(exc, file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())

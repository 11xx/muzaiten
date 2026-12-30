# Fold data and conformance corpus

The fold is compiled at build time: `tools/foldgen.py` reads the tables and
Unicode's character database and writes one entry per code point, so folding
is a table lookup per character. The hand-authored tables live in
`src/search/fold/tables/`, one JSON file per script family (`latin`,
`punctuation`, `greek`, `cyrillic`, `armenian`, `georgian`, `kana`, `han`,
`hangul`, `thai`, `brahmic`, `abjad`, `other`); each file's `_doc` key
describes its fields. Letters the
tables don't list are derived from their Unicode names where the name spells
the sound (`LATIN SMALL LETTER D WITH HOOK` reads `d`, Ethiopic, Cherokee and
Canadian syllabics read their syllable names).

Han readings and simplified forms of the essential ideographs are
hand-authored in `src/search/fold/tables/han/`: one file per national
standard set (`gb2312`, `big5`, `jis`, `ksx`), each listing the ideographs no
earlier set has. Each tab-separated row has an ideograph, its Hanyu Pinyin
readings with tone marks (most common first; `-` for none), and the
simplified form a traditional or variant ideograph folds to (empty when it
keeps its written form).

Each variant family folds to a BMP common simplified form when a reference
gives one, otherwise to a General Standard form, including astral forms.
When neither exists, its BMP member remains the fold key and astral variants
fold back to it. Only a family without any BMP or General Standard member
uses its unique member directly named as simplified by Unihan or OpenCC.
An earlier rule naming several members stays a reviewed choice among those
members; the fourth rule cannot override them. The provenance checker accepts a
consistent listed target with its mapping records and an exact reviewed
`family-target` row for each table member.

In `tgh`, one valid `kTGHZ2013` reading is the default. With several,
the zh-Hans `kMandarin` reading leads when it is among them; disagreement
with the evidence order requires an exact reviewed choice. Dictionary page
order provides no preference. Every other rank follows mainland and evidence
precedence, then frequency, HDZ order and pinned source listing order.
Tied blocks are reported at every rank; reviewed orders stay within a block.
CNS-only defaults without a source preference follow the reviewed CNS listing
order class, with individual reviewed defaults 䊷 zī, 𠂲 zǎo and 𢤌 guā.
饹 retains `gē le`;
the 饸饹 word reading covers that compound.

The authored files proceed through `tgh`, `big5-2`, `core`, `uro`, `exta`,
`extb`, `extc` and `cns` after the four essential sets. A file declares full
coverage with a `# complete` header line; a file without it may still be
partial while its set is being authored.

Six partial rare files contain 1,266 ideographs with every exactly attested
reading under each character and per-value provenance. The `tgh` table covers
1,233 General Standard characters; 䓨, 缊 and 飏 stay in the generated Unihan
tier while their family keys await a decision. Reviewed forms join 䜣→欣,
俫→徕, 刬→铲, 劄→札 and 鸮→枭. The Extension B companion 𡻎 reads `xī`
and folds to 嶲, keeping their native searches together. Essential-table policies
remain separate: 匙 has `chí shi`, with `shi` in 钥匙; Japanese-only 蟐 and 笹
have no Mandarin reading. The native pairs 𧭈/𫍾 and 𨰥/𫔕 retain reviewed
continuity despite competing Unihan variants. 線 folds to 线 while 缐 keeps its
written key; a versioned reviewed family partitions the four source forms and
retains all three excluded raw source relations. A new split requires pinned
evidence documenting distinct use or a written-use restriction.
麪 retains the reviewed common form 面. Essential mappings for 餽, 関, 顕, 賛,
闘, 錬, 鑵, 鴈 and 饍 are explicit policies rather than guarded source joins.

Rare tables carrying source-pin headers require exact entries in
`tools/fold-han-source-terms.json`, scoped NOTICE attribution and complete
license copies. The CNS pronunciation and code-mapping route is
OGDL-Taiwan-1.0: attribution names 數位發展部, year 2026, the full dataset title
and release 20260805, with the license statement/link and provider site credit.
The year follows the release version; it is not a claimed source copyright year.
An OpenCC modified-content notice appears only on a table or sidecar containing
OpenCC-attested mappings. Missing source terms cannot be waived by a reviewed
reading or mapping disagreement. The source-terms registry and NOTICE do not
establish corpus compatibility. Distribution inventories distinguish available
reference terms from tables actually present.

Other ideographs with Unihan data read from Unicode's Unihan database:
`tools/fold-han-data.py` generates `src/search/fold/unihan/han_pinyin.tsv`
and `han_simplified.tsv` from a pinned Unihan release, leaving out the
authored ideographs (Unicode License v3, see `UNICODE-LICENSE.txt` there).
The generator and checker pin Unihan 18.0.0 and verify its archive hash,
independently of Python's Unicode version. Generated keys and mapping targets must lie in the
shared unified-Han output ranges and have category `Lo` in the build interpreter's Unicode
database; reference entries for unrecognized characters are excluded from output.
A default mapping to an unsupported target is withheld without selecting another
variant; its source relation remains available to the provenance graph.
Generation is byte-repeatable with the same reference, authored tables and
runtime categories. The TSV headers record both Unicode versions and the
source URL and hash; generated C++ tables and assembly headers record the build
UCD version. Authored tier membership, outer coverage checks and foldgen use
the same output predicate. The scoped [Han NOTICE](../../src/search/fold/tables/han/NOTICE)
retains the exact archive copyright notice; binary installs include it and the
complete Unicode license under `share/licenses/muzaiten/`.
The provenance relation graph includes Extension J vertices from the full pinned
reference independently of runtime-assigned output membership. Selected partial
assembly never marks the surrounding tier complete.
`tools/fold-han-data.py check` compares the authored tables with Unihan and
Taiwan's CNS 11643 open data for reading attestation,
including the exact tone of every reading across simplified and traditional
counterparts. Direct CNS evidence admits the exceptional syllables `piā`, `yái`,
`nuí`, `sēi` and `gué` unchanged. Its nucleusless `q` token remains unresolved
and cannot attest a reading. CNS evidence lists preserve phonetic-file order.
The pinned `cns-mou3/1` rule keeps standard-list `mǒu`, excludes Unicode-import
fill rows, and quarantines uncertain source classes and eight 某-containing
imports. Excluded and quarantined readings provide no tones or family-target
evidence; a sole quarantined reading blocks approval. Raw witnesses remain
available for audit, and the rule refuses another CNS Properties pin.
Mandarin prefixes in Unihan's `kSMSZD2003Readings` pass the same syllable
admission. Malformed and polysyllabic tokens are held with raw witnesses.
This field contributes to the Unihan lineage and tier membership; it does
not establish mainland precedence or override essential-table policies.
It reports `family-target` disagreements for astral variant
families and `variant-guard` findings for unsupported semantic variant folds.
Rare files and tables marked with `# schema: fold-han-provenance/1` require a
matching provenance sidecar and their prediction batches. `--provenance DIR`
and `--predictions DIR` select these artifact directories; essential tables
without the marker keep their authored-data checks. The `provenance` kind audits
reference pins, readings, evidence order, mapping relations and NOTICE attribution.
For marked tables this audit owns default selection, reading order, simplified
mappings, family targets and variant guards; the older `archaic`, `simplified`,
`family-target` and single-candidate `variant-guard` rules apply to unmarked tables.
Other checks, including OpenCC disagreements, retain their rules. See
[rare Han records and assembly](../../tools/fold-han-rare.md) for formats and exact
reviewed choices. With no file arguments it requires the four essential tier
files and checks rare files that exist; explicit file arguments select the
character files. The word file is checked from `--words` or `words.tsv` in the
authored directory. Reviewed rows in `tools/fold-han-reviewed.tsv` match an ideograph
or word, finding kind, authored value and reference value, followed by the
reason for the decision. Rows in `tables/han/words.tsv` use
`word<TAB>reading[<TAB>second reading]`: the word may use any Han spelling;
its key folds to simplified forms at build time, and rows whose keys coincide
merge their readings. Each tone-marked reading has one syllable per character.
Each polyphonic word span or unmatched character contributes its readings in
authored order. Search combines these choices across a title, including
choices in separate Han runs. A matched word supplies its whole reading; its
characters do not add independent alternatives. The all-first and all-second
combinations come first, then other combinations with fewer changed
positions. A title contributes up to 64 pinyin variants; longer titles
enumerate whitespace- or slash-separated runs in lockstep when their full
product exceeds that limit. Each such run lists every uniform combination
right after all-first: for each k, every position takes its k-th reading, or
its first where it has fewer. A repeated character therefore keeps each of
its readings: 轧轧轧轧 reads `gagagaga` as well as `yayayaya` and
`zhazhazhazha`.
Chinese word lookup folds
each character to its simplified form first, so a word row also supplies the
reading for traditional and variant spellings. Japanese seed readings match the written characters. Han runs use forward and backward longest
matches; the segmentation with fewer pieces wins, then the one with fewer
single characters. When those counts tie, the segmentation that leaves more
function words as single characters wins; backward matching breaks the final
tie. Every word row supplies its reading, including rows whose reading agrees
with the simplified characters’ defaults.

The Han checker also checks word format, each syllable against its character's
authored reading or Unihan default, and each toneless reading against
CC-CEDICT. An identical second reading is a format finding. Findings are
`format`, `duplicate` (a row adds no reading to an earlier row with the same
key), `joined-key` (the key hides the first reading of a spelling that folds
into it), `reading`, `cedict` (the dictionary lists the word only with other
readings), `uncommon` (the dictionary has no entry), `edge-particle` (a word
edge lacks a particle reading), or `opencc` (the authored simplified form
differs from OpenCC's first mapping).
`edge-particle` reports a word whose first or last character lacks its particle
reading in both authored readings; a reviewer adds that reading or records why
the word should keep its existing readings. `opencc` reports a simplified form
that differs from OpenCC's first traditional-to-simplified mapping, including
another listed target; a reviewer chooses the intended fold or records the
disagreement. CC-CEDICT supplies word checks. OpenCC supplies comparison targets
and variant-family relations; attributed rare tables can contain selected and
transformed mappings from its pinned dictionary. A listed second candidate is
not its preferred first output. The raw reference dictionaries stay in the
checker cache.
The checker downloads them to
`$XDG_CACHE_HOME/muzaiten-tools/` (`~/.cache/muzaiten-tools/` by default, apart
from the application's own cache) on first use and prints its date line with the word
findings. Use `tools/fold-han-data.py check --words FILE` to check a word table
outside the repository. Reviewed word findings match the word, kind, ours and
reference fields in the same way as character findings.

The conformance file `src/search/fold/fold_cases.tsv` holds one UTF-8 case per
line: `input<TAB>primary fold`, optionally followed by `<TAB>`-separated
alternate readings. A row with one expected field checks the primary fold; a
row with more checks every distinct fold, in order. Blank lines and lines
beginning with `#` are comments.

`python3 tools/fold-sweep.py --base master` compares the current working tree's
fold segments with a detached base revision that provides `Fold::foldSegments`.
The sweep owns a detached worktree at `muzaiten-tools/fold-sweep/base` in the
same cache directory; `--base-tree DIR` selects another detached tree, and a
tree checked out on a branch is refused. The base build sits beside the tree,
in `<tree>-build`. The sweep builds only the search library in each tree and
checks CC-CEDICT spellings and readings, the phrase corpus
`tools/fold-sweep-phrases.tsv`, optional `--corpus FILE` line corpora labelled
`corpus:<stem>`, and an optional `--library FILE` copy of a library database. Each
phrase row is `text<TAB>expected fold`, where the expected fold is an ordinary
reading or the simplified form a query written in the other script folds to.
The library option refuses files inside the live data directory and counts
skipped values containing line breaks or the segment separator.
`--report FILE` writes every changed or broken row as TSV; `--examples N`
limits printed examples per class.

`worse` loses an expected reading, `better` gains one, and `still-broken` marks
an expected reading (a phrase's or a CC-CEDICT entry's) absent on both sides. `primary` changes the
first segment, `lost` removes another segment, `gained` adds one, and
`reordered` changes only the order of alternate segments. Unchanged
rows appear only in counts. `--fail-on-regression` exits with status 1 if any
expected reading that worked in the base stops working in the current tree.
Input, checkout, and build errors exit with status 2.

## Developer benchmark

`build/tests/bench_search --append-capacity` compares one-shot index construction
with the streaming append path on the same synthetic records. It runs a bounded
29,921-record fixture and a 299,210-record fixture in separate processes, uses the
worker's 3,000-record batch size, and reports elapsed time, resident-memory
high-water mark, observed buffer capacity changes, index generation, and matching
digests. The mode does not open a library database and is not part of CTest.

`bench_search --synthesize FILE --tracks N` writes a new library database of N
deterministic tracks with mixed-script tags: plain and accented Latin, Japanese
kana and kanji with romaji sort names, Chinese with polyphonic characters, and
Hangul. The other modes take such a file, or any copy of a library, with
`--library FILE` and work on a private copy:

- `--cold-build` streams the worker's 3,000-row batches into an index, prints
  the time to the first batch and to the whole index, and a SHA-256 of the
  cache bytes those records serialize to (`--digest-out FILE` also writes it).
  It then times reading the rows alone, the record fold alone, and the primary
  fold against every segment, all on one thread.
- `--refresh` runs a search worker through a cold build and its cache write,
  edits one track, and times the background refresh that follows while the
  stale cache serves queries.

# Library search

Press `4` to open the search view. Type to filter interactively; all terms
AND together in any order.

Matching is by **sound/shape, not encoding**: both the query and the library
are folded to a lowercase ASCII-leaning form before matching, so accents,
scripts and look-alike punctuation don't get in the way. `cafe` finds `Café`,
`11:11` finds `11∶11`, `don't` finds `don’t`, Greek and Cyrillic transliterate
(`σωκρατης` ↔ `sokrates`), Korean matches by romanization (`ak dan chil` →
`악단광칠`), Japanese by romaji (`sanshin no hana` → `三線の花`), and Chinese by
pinyin (`yinyue` → `音乐`). Picard/MusicBrainz `*sort` reading tags fill in
proper-noun readings (`utada` → 宇多田ヒカル). Typing the original script still
matches too, and a kanji or hanzi matches the words that contain it. Scripts
whose reading depends on the surrounding letters (CJK ideographs, Thai, Lao,
the Indic scripts, Sinhala, Myanmar, Khmer, Arabic, Hebrew, Syriac, Thaana,
Tibetan)
match as written when typed in their own script, ignoring Arabic and Hebrew
vowel marks and letter variants.

Many scripts are romanized more than one way, so the library side keeps every
common reading and a query matches any of them:

| Script | Readings a query can use |
|--------|--------------------------|
| Latin | `muller`, `mueller` and `miller` for `Müller`; `bjork`, `bjoerk` |
| Greek | letter by letter (`eycharisto`), modern (`efcharisto`), phonetic (`efharisto`, `yiorgos`) |
| Cyrillic | `khrushchev`, `hruschyov`, `hruscev`; Ukrainian, Belarusian and Serbian spellings when the text uses their letters |
| Armenian | Eastern (`yerevan`, `hayastan`) and Western (`hayasdan`) |
| Korean | syllable by syllable (`hangukeo`), as pronounced (`hangugeo`), McCune-Reischauer (`pochonbo` for `보천보`), conventional name spellings (`lee jieun` for `이지은`, `kim taehyung` for `김태형`, `kye young` for `계영`) |
| Japanese | wapuro (`toukyou`), Hepburn (`tokyo`); common kanji through a seed dictionary |
| Chinese | toneless pinyin; every authored reading of a polyphonic character can match, and choices combine across a title. Word readings settle their whole span (`yinyue` for `音乐`, `chongqing` for `重庆`) |
| Thai | RTGS (`sawatdi`, `khopkhun`) and the common spelling (`sawasdee`, `khobkhun`, `jai`); words spelling rules misread come from a word table (`ching` for `จริง`) |
| Lao | standard (`viangchan`) and French-style (`wiangjan`) |
| Arabic, Persian, Urdu | vowel marks when written; otherwise the consonants with ا و ي as vowels (`mhmud`), with a first-syllable a (`habibi`, `salam`), and in el-/ou/ee spelling (`nour`, `eljadeed`) |
| Hebrew, Yiddish | points when written (`bereshit`); otherwise soft (`tora`) and hard spellings with a first a (`shalom`, `torah`) |
| Syriac, Thaana | their vowel marks (`dhivehi`) |
| Tibetan | Wylie, syllables joined (`smonlam`, `lhasa`, `bka'`), and without the a-chung apostrophe (`bka`) |
| Indic, Sinhala, Myanmar, Khmer | common (`kamla`, `zindagi`, `dilvale`), with every inherent vowel (`kamala`), and the ee/oo spelling of film titles (`deewana`, `phool`, `dilwale`) |

For conventional Korean name spellings, the first syllable of each Hangul word
uses the surname table, with two-syllable surnames matched before one-syllable
ones. Remaining syllables use common given-name spellings when listed and
Revised Romanization otherwise.

Thai native marks remain distinct even when their readings are related: `ป็อด`
and `ป๊อด` both have `pot`/`pod` Latin readings, while a native `ป็อด` query
does not match native `ป๊อด`. The `็อ` spelling before a final consonant
reads short `o`, as in `ล็อก` (`lok`). Japanese kanji readings come from a seed list: `三線`
has `sanshin`, while standalone `線` has no Japanese `sen` reading.

Traditional and simplified Chinese characters match each other. Half-width
and full-width forms, styled "fancy text" letters (`𝓗𝓮𝓵𝓵𝓸`, `🅲🅻🅴🅰🅽`), macOS
decomposed file names, and digits of every script fold like their plain
counterparts.

The result list always keeps a highlighted cursor you move with the arrow or
`Ctrl+P`/`Ctrl+N` keys while the search box keeps focus, fzf-style.
`Esc`/`Ctrl+G` first clears the query, then (when already empty) releases the
text box so `1` and `2` switch views; `/` jumps back into the box. The folded
index is cached on disk, so opening search is near-instant on a warm cache;
loading it also builds in-memory character masks that let a query skip fields
that cannot match. As a query narrows while typing, search rechecks only the
previous matches; an index update or changed exclusions starts a fresh scan,
and a superseded query stops scanning. A cold or stale cache streams results
in as it builds (and refreshes quietly in the background, shown by a small
"updating index" note). Deleting the cache file is harmless — it rebuilds on
next open.

A build reads tracks in batches of 3,000 and folds each batch on up to 12
threads, one fewer than the processor's cores; the first batch is searchable
as soon as it is folded. On a 16-core machine a 100,000-track mixed-script
library shows its first results in under 0.1 s and is fully indexed in one to
two seconds; a background refresh after one edited track takes about as long.

Freshness is tracked by a persisted database identity and search-content revision.
SQLite triggers advance that revision for searchable track metadata, rating
overlays and library-root visibility. Publishing a replacement MPD catalog
advances the revision in the same transaction. Playback settings and scan
bookkeeping do not invalidate the cache. An unchanged warm load reads the
revision record directly. Incompatible caches are rebuilt automatically.

Legacy cache builders read local and MPD records under one database snapshot.
An explicitly selected Core desktop searches captured local files and
published MPD catalogues from one Core snapshot. A local result retains
the exact file and any edition membership and uses the active recording
rating for the installation's listener. An MPD result carries the imported
path and metadata. Before installing an index or publishing a cache, the
builder rechecks the Core installation, local catalogue revision, enabled
local roots and published MPD revision. An unchanged scan reuses the warm
index. GUI
queries can use a completed index while its cache is being serialized and
compressed on a separate thread. Each search worker persists one immutable
record snapshot at a time and coalesces pending writes to the latest completed
build. It checks the build generation and source signature again before
atomically publishing the complete cache. Canceled or failed builds do not
publish a partial cache, and a source change during building or persistence
schedules another refresh. Closing search cancels persistence; the next open
rebuilds if there is no valid saved cache. The status label's tooltip reports
its cache decision and source revision.

## Keybindings

See the [Umber shortcut table](umber.md#keyboard-shortcuts). In Search,
`Ctrl+F` toggles fuzzy matching, `Ctrl+S` toggles semantic search and
`Tab` or `Ctrl+Space` marks a row.

An explicit rebuild bypasses the saved cache and reads the database, including
metadata changes that leave the file count and maximum modification time unchanged.
Rapidly superseded queries are coalesced before scanning the index.

<details>
<summary>Historical Qt Widgets search shortcuts</summary>

| Key | Action |
|-----|--------|
| `Enter` | Add selected (or cursor) results to queue |
| `Alt+Enter` | Add to queue and play immediately |
| `↑` / `↓` / `Ctrl+P` / `Ctrl+N` | Move the result cursor |
| `PgUp` / `PgDn` / `Home` / `End` | Jump the cursor |
| `Tab` | Mark current row, advance cursor |
| `Ctrl+Space` | Toggle mark on current row |
| `Ctrl+A` | Mark all results |
| `a` (browse mode) | Add selected results to playlist |
| `Ctrl+F` | Toggle fuzzy mode (default: exact orderless substring) |
| `Esc` / `Ctrl+G` | Clear the query; press again to leave text-input mode |
| `/` | Return focus to the search box (from browse mode) |
| `Ctrl+S` | Open semantic search (describe the music) |
| `F5` (or re-press `4`) | Rebuild the search index |
| `Ctrl+scroll` | Adjust result row height |
| Double-click | Play now |
| Right-click | Full track context menu (play/queue/radio/taste/copy path/…) |

</details>

Exclusion patterns in `Settings > Search ranking...` apply to GUI results. The
status line reports matches hidden by those patterns for the current query.
It clears the pending count without shifting the search field while a query is
running. Terminal search ignores GUI exclusions.

## Query syntax

| Pattern | Meaning |
|---------|---------|
| `miles blue` | Both "miles" AND "blue" anywhere in the record (orderless) |
| `!classical` | Negate: exclude tracks containing "classical" |
| `^miles` | Prefix anchor: field must start with "miles" |
| `blue$` | Suffix anchor: field must end with "blue" |
| `'exact` | Force exact match in fuzzy mode |
| `!'clsc` | Fuzzy mode: exclude fuzzy matches of "clsc" |
| `'blue'` | Whole word: "blue" with a word boundary at both ends, not "blues" |
| `jazz \| blues` | Either term: a lone `\|` ORs the terms beside it |
| `artist:davis` | Match only in artist/album-artist field |
| `album:blue` | Match only in album title |
| `title:what` | Match only in track title |
| `path:/music` | Match only in file path |
| `ext:flac` | Exact file-extension filter (the name on disk) |
| `codec:vorbis` | Codec filter; differs from `ext:` for containers, so an `.oga` may be `vorbis`, `opus` or `flac`, and an `.m4a` may be `aac` or `alac` |
| `khz:>=96` | Sample rate ≥ 96 kHz |
| `hz:=44100` | Sample rate = 44100 Hz |
| `kbps:>320` | Bitrate > 320 kbps |
| `ch:=2` | Stereo (2 channels) |
| `rating:>=80` | Effective rating ≥ 80/100 |
| `year:>=2000` | Release year ≥ 2000 |
| `dur:>3:30` | Duration > 3 min 30 sec |

Bare numbers in `year:`, `rating:`, `khz:`, `hz:`, `kbps:` and `ch:` mean
at least that value; use `=` for equality. A bare `dur:` value means exact
duration.

The codec is recorded when a file is scanned. A library scanned before codecs
were read separately from extensions still stores the extension there, so
`codec:alac` finds nothing until `Library > Force full rescan` re-reads those
files.

Combine freely: `miles ext:flac rating:>=80 !live`, or
`'blue' artist:davis | artist:coltrane !live`

A field can have more than one folded form: its display text and its sort
name (`The Wall` and `Wall, The`). Anchors and fuzzy matching check each form
on its own, so `^wall` and `the wall$` both find that title. Exclusion globs
with a leading or trailing `*` behave the same way.

Fuzzy mode matches and scores with fzf's algorithm and follows fzf's
operator rules. A bare term matches its letters in order with gaps
(`mlsdvs` finds `Miles Davis`), within one field and one folded form of it.
A negated term, an anchored term and a `'` term match exactly, as in
plain mode, and `'` on a negated term makes the exclusion fuzzy again
(`!'clsc` drops `Classical`).

Both modes take fzf's whole-word and OR operators. A term quoted at both
ends, `'word'`, matches the exact text with a word boundary on each side: the
start or end of the field, or a character that is not a letter, a digit or a
combining mark. `'rock'` finds `Rock and Roll` and `Don't Rock (Live)` but not
`Rocky`. Apostrophes and underscores bound words too, and a word beside an
underscore ranks below the others. CJK ideographs are letters, so `'东京'`
finds `东京 夜曲` but not `东京都`. `!'rock'` excludes only the whole word,
`^` and `$` outside the quotes anchor it (`^'the'` finds `The Wall`, not
`Theme`), and a field prefix goes inside them (`'artist:can'`). Unlike fzf,
which reads `^'the'` as the literal text `'the'` and drops the `$` of
`'the'$`, the anchors combine with the quotes, and a combining mark (as in
Devanagari or Thai) continues a word instead of ending it.

A lone `|` ORs the terms on either side of it, and binds tighter than the AND
between terms: `^core go$ | rb$ | py$` finds tracks with a field that starts
with `core` and one that ends with `go`, `rb` or `py`. Every kind of term can be an alternative,
field and numeric ones included (`artist:davis | album:davis`,
`year:<1970 | year:>2010`), and a negated one is satisfied when its text is
absent: `!live | acoustic` keeps studio tracks and live acoustic ones. A
track matching several alternatives ranks by its best one. As in fzf, a `|`
before the first term or right after another `|` is literal text, a trailing
`|` does nothing, and `a|b` without spaces is one term. In a terminal, quote
the query so the shell does not read the bar as a pipe:
`muzaiten search 'beatles | stones'`.

A fuzzy free-text term matches a file path within one folder name or the
file name, the library's own root folders included, so letters scattered
across several folders do not add up to a match. A term containing `/`, and
any `path:` term, matches the whole path, across folders. Panel search
(`/`, `Ctrl+F` for fuzzy) follows the same rules.

Literal text in exclusion globs folds like a search query, so `*café*`
matches `Café`, and `*東京*` matches the simplified primary fold of `東京`.
`*` and `?` remain wildcards, and each glob matches one folded form at a time.

## Ranking and exclusions

`Settings > Search ranking...` opens a panel that controls how results are
ordered and what is filtered out:

- **Ranking criteria** — an ordered list (top = highest priority). Each row
  is a criterion with a direction: Relevance, Audio quality, Preferred
  directory (with a path), Library order (the same grouping as the rest of
  the app), or a single sort field. The default is **Relevance → Audio
  quality → Library order**, so the most relevant matches come first and,
  among equally relevant ones, higher-quality audio (lossless / higher
  sample rate) floats up. Move a criterion above Relevance to make it
  dominate the matched results.
- **Audio quality** scores lossless codecs first, then sample rate, then
  bitrate/channels. (Bit depth is not scanned yet; it will factor in once
  it is.)
- **Exclude patterns** — glob patterns (`*`, `?`) that drop results
  entirely, each scoped to the file path or to any field. Excluded tracks
  stay out of ranking and the result list. Examples: `*/Podcasts/*` (Path),
  `*.m4b` (Path), `*live*` (Any field).

Ranking and exclusion changes apply live and persist across restarts.
For a nonempty GUI query, a muted count beside the result count shows how many
matching tracks the exclusion patterns hide. It counts each track once, even
when several patterns match, and remains visible when no results remain. It
does not include tracks omitted by the display limit. Terminal searches,
including the fzf picker, ignore the GUI's saved exclusion patterns and search
the full indexed library.

## Search from the terminal

`muzaiten search` runs **entirely client-side**, opening the library
database and the shared folded-index cache directly, so it works whether or
not the app is running:

```sh
muzaiten search sanshin            # TSV: path  title  artist  album  date  ms  rating
muzaiten search --plain utada      # human-readable blocks
muzaiten search --limit 5 --json jazz
muzaiten search --fuzzy nhuage     # fuzzy instead of exact substring
muzaiten search --refresh          # rebuild the cache; --clear-cache to drop it
muzaiten search --cache-info       # JSON decision, source revision and record count
```

With no query in a terminal (and `fzf` installed) it launches an **fzf
picker** over the whole library — multi-line rows, romaji matches kanji,
`Enter` queues the selection and `Alt+Enter` plays it. Piped, a bare `search`
dumps the whole library as TSV. In a terminal without fzf, it reports an error;
pass a query or pipe the output instead. First run builds the cache
(a few seconds); later runs reuse a fresh cache. Stale caches are rebuilt for
normal CLI searches and the picker without requiring `--refresh`. The picker
streams a fresh cache to fzf and releases each row's metadata as it goes;
rebuilding a missing or stale cache holds the records until it has written the
replacement file. Query-based searches and noninteractive dumps load the full
index in memory.

`--cache-info` resolves the cache without displaying library contents. Its
`muzaiten-search-cache/1` report includes `reason`, `used_cache`, `rebuilt`,
`source_revision` and `track_count`. Reasons include `hit`, `content-revision`,
`database-identity`, `database-path`, `schema-version`, `fold-version`,
`missing-cache`, `invalid-cache` and `forced-refresh`. In the picker, an invalid
cache detected after streaming has already emitted rows fails rather than
mixing a second database stream into those rows; retry with `--refresh` in
that case.

For free-text *meaning* search ("melancholic shoegaze") press `Ctrl+S`
inside the Search view: a semantic search dialog embeds the description
with the CLAP provider and ranks the analyzed library by audio similarity,
with play/queue actions on the rich result rows. Repeat queries answer
instantly from the shared query-vector cache. The same engine drives
`muzaiten semantic-search`; see [radio.md](radio.md) for the analysis
pipeline behind it.

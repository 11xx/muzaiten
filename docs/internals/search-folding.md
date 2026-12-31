# Search readings and the conformance corpus

Search compares folded text: a lowercase primary form of a field, and each
other way it can be read. The readings come from
[libfold](https://github.com/11xx/libfold), vendored in `third_party/libfold`.
Its tables are compiled in, so the build needs only a C compiler.

`src/search/fold/Fold.h` is the one interface the rest of the application
uses. The index stores `foldSegments()`, which is the primary fold followed by
the readings, separated by U+001F. A query is folded with `foldText()`, the
primary fold alone, and looked for inside each segment. A sort name from the
tags adds its own segments after those of the name it belongs to.

Every libfold convention that is on by default is used. The layer adds one
spelling: a text with the repeat mark 々 is also stored with the mark written
out, so `佐佐木` finds 佐々木. A long, ambiguous text has more combinations of
readings than are kept, at most 128. Its primary fold is always there, so a
query in the text's own script still finds it.

`highlightPositions()` maps a match back to the original text with the source
positions of `foldAll()`. A character without a letter of its own is lit with
its neighbours: a combining mark with its letter, any other silent character
when both neighbours are lit.

## Changing the version

```sh
scripts/refresh-libfold LIBFOLD_CHECKOUT v0.3.0
```

This replaces `third_party/libfold` with the sources, full tables, notice and
licence copies of that tag. `SOURCE` records the tag and commit, and
`test_vendored_stack_integrity` checks every file against `SHA256SUMS`. To
correct a reading, change it in libfold and take a new version.

`cacheSignature()` mixes libfold's signature, which covers its engine, tables
and conventions, with the revision of the layer. The search cache and the
catalogue projection store it and are rebuilt when it changes. Raise
`kRevision` in `Fold.cpp` when the layer itself adds or removes a spelling.

## Conformance corpus

`tests/fold_cases.tsv` holds one UTF-8 case per line:
`input<TAB>primary fold`, optionally followed by `<TAB>`-separated readings.
The primary fold must match exactly. Each further field must be among the
readings, and readings that are not listed are allowed. Blank lines and lines
beginning with `#` are comments.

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

## How often the right song comes first

`build/tests/bench_search_quality` generates a catalogue with invented names,
types what somebody looking for one of its songs might type, and counts how
often that song is the first result or among the first ten. Each query kind has
a row: the title alone, words in any order, only the beginning of each word, one
slip in a word, missing punctuation and so on. The results pass through the
default ranking, as they do in the player.

A seed always gives the same catalogue and queries, so two builds compare
directly. Use one seed while working on a change and another, unseen one for the
final figures. `--misses KIND` prints each query of one kind whose wanted song
was not first, with the song that was. The program needs no library and is not
part of CTest.

```sh
build/tests/bench_search_quality --seed 1
build/tests/bench_search_quality --seed 1 --misses title
```

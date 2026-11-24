# Mahaf playlist roundtrip specimen v1

The playlist has four current places and one former place. The first two
places reference the same recording through different source passages.
The third place references a separate recording with evidence for the same
MusicBrainz recording identifier. The fourth has the same title and artist
display and no evidence for that identifier. The full source history includes
two versions, a move, a removal, a proposal, a baseline, episode IDs, a
private provider observation, and a private binding. The separately imported
History selection carries three event IDs. Two describe separate plays of the
same recording at the same timestamp.

## Run

Use an existing Muzaiten build and a Mahaf CLI with MZT 1 draft 4 support.
Set `MAHAF` to the absolute executable path and `MUSIC_DATA` to a clean Music
Data checkout at `be04ae5e6d184604845b54be22df8ace4ba75ade`. The
optional check uses Bubblewrap, D-Bus, Xvfb, xauth, and xdotool to run the
desktop on a private display, move a row and undo that move with the keyboard.

```sh
cmake -S . -B build -DMUZAITEN_LASTFM_API_KEY= -DMUZAITEN_LASTFM_SHARED_SECRET=
cmake --build build -j2 --target muzaiten muzaitenctl mdm-conform \
    test_musicdata_codec test_domain_core_caller test_domain_paired_caller
sha256sum -c tests/musicdata/fixtures/mahaf-roundtrip-v1/SHA256SUMS
tools/test-session build bash -ec '
    mkdir -m 1777 /tmp/.X11-unix
    exec xvfb-run -a -s "-screen 0 1280x900x24 -nolisten tcp -extension GLX" "$@"
' bash python3 -uB tests/musicdata/check_mahaf_roundtrip.py \
    build "$MAHAF" "$MUSIC_DATA/bin/mdcheck" build/mahaf-roundtrip-v1
```

Use a fresh output directory within the build directory for every run. The
check retains synthetic exports there and removes the private stores. It
compares the exports with the reference reader, and compares ordinary sharing
with the pinned projection. The private History selection is checked through
Muzaiten and the reference reader. Mahaf reads and writes the playlist
carrier. A Mahaf store may assign local handles, so the returned portable IDs
are checked from a fresh export.

The reference run used Mahaf `a58a6e2521f819c036e500f9c886d4675ff2c098`
with music-data pin `f12178d72c4961b3689d3c6182dd0f9a870ac6fb`.
Both pins identify draft-4 corpus
`0563d34f6cfb188ac71ecde0d9682933701d379196a91061d00b7d80cb06dc43`.
The check prints the product and reference versions it actually invokes.

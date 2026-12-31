# Search

Press **4** and start typing. Try `miles blue`. The two words can appear
in either order, even in different fields, so Miles Davis and *Kind of Blue*
can supply one word each.

Use the arrow keys to highlight a song. **Enter** adds it to the queue.
**Alt+Enter** plays it now. Press **Tab** to mark a song and move on,
or **Ctrl+Space** to mark it without moving. **Esc** clears the query.
Press it again to leave the text box and `/` to return.

## Names in other scripts

You can type the name as written, leave out accents or try a reading in
Latin letters. Both `bjork` and `bjoerk` find Björk. Try `sanshin no hana`
for 三線の花, `ak dan chil` for 악단광칠 or `yinyue` for 音乐.
A reading saved in a sort tag can also help with a person's name.
When a name has several readings, try the original spelling too.

## Query syntax

| Type | Find |
| --- | --- |
| `miles !live` | Matches for miles without live |
| `artist:davis album:blue` | Davis in artist or album artist and blue in the album title |
| `title:what` | What in a song title |
| `^miles` or `blue$` | A field starting with miles or ending with blue |
| `'rock'` | The whole word rock, excluding Rocky |
| `path:/music ext:flac` | FLAC filenames in a matching path |
| `codec:alac` | Apple Lossless audio, including files named .m4a |
| `year:>=2000 rating:80` | Songs from 2000 onward rated at least 80 out of 100 |
| `dur:>3:30` | Songs longer than three and a half minutes |
| `khz:>=96`, `hz:=44100`, `kbps:>320`, `ch:=2` | Sample rate, bitrate or channel count |

With numbers, use `=` for an exact value. A bare number means “at least”
except for duration, where it means an exact length.

Put spaces around `|` for alternatives. In `artist:davis | artist:coltrane !live`
either artist can match and the exclusion applies to both. The bar joins
the terms immediately beside it.

Press **Ctrl+F** to toggle fuzzy matching. Now `mlsdvs` finds Miles Davis.
The letters must appear in order in one field. A leading apostrophe
makes a term exact again. An ordinary exclusion stays exact. Use `!'clsc`
to exclude fuzzy matches for clsc.

To search by sound, press **Ctrl+S** in Search or **Ctrl+Shift+F** from
another view. This opens a separate dialog and needs the full
[sound analysis add-on](semantic-analysis.md).

## Ranking and exclusions

A name typed in full comes first. For `river`, songs called River go before
River of Glass, and an exact artist or album name goes before songs that only
contain its words. `river davis` puts River by Davis above longer titles by
the same artist. A studio version goes before a title with an addition such
as (Live) unless you type the addition.

In **Settings > Search ranking...**, put the most important criterion
first. By default muzaiten compares relevance, then audio quality, then
library order. Quality combines lossless encoding, bit depth, sample rate,
bitrate and channel count. Give a preferred folder higher priority if
you keep multiple copies.

Use `*/Podcasts/*` on paths to leave podcasts out. The count beside the
results tells you how many matching songs your rules hid. The terminal
and its picker ignore these desktop exclusions.

## Search from the terminal

```sh
muzaiten search 'beatles | stones'
muzaiten search --fuzzy --limit 5 --json mlsdvs
muzaiten search --cache-info
```

A query works even when the player is closed. Without a query, a terminal
opens the fzf picker and a pipe gets the whole library as tab-separated
text. To queue a pick, start the player first.

Press **F5** in Search to refresh the index. The first read can take longer.
Building the index has a default limit of 300,000 records, including MPD
tracks. If the library exceeds it the read can fail. Limiting the number
of results on screen won't reduce that work.

# Playlist import in JSON Lines

Select **Playlists > Import playlist...** to read JSONL. The desktop also
accepts other [playlist formats](../playlists.md#import-a-track-list).
The runtime accepts up to 8 MiB and 10,000 parsed entries. Use **Exact only**
to restrict matching. Check the result against the source list.

## File format

Write one UTF-8 JSON object per line, without an enclosing array. Blank
lines and lines starting with `#` after trimming whitespace are ignored.
Malformed and unusable lines are skipped without a skip count. An input
with no usable entries yields **No playlist entries found**.

## Optional playlist header

Only the first content line can supply a header. Its sole key must be
`playlist`, with an object value. The import creates a playlist in either
store. The name entered in the dialog takes precedence over the header,
then the source or filename and finally **Imported Playlist**. Reusing a
name creates a separate list.

```json
{"playlist":{"name":"Late Night 2019","comment":"from YouTube Takeout 2024-01"}}
```

| key       | type   | required | meaning                       |
|-----------|--------|----------|-------------------------------|
| `name`    | string | no       | suggested name |
| `comment` | string | no       | playlist-level note           |

## Item lines

Every non-header content line is one playlist item.

| key          | type    | required          | meaning                                                        |
|--------------|---------|-------------------|----------------------------------------------------------------|
| `title`      | string  | yes\*             | track title                                                    |
| `artist`     | string  | no                | primary artist; multiple artists as `"A, B"`                   |
| `album`      | string  | no                | album title (improves match disambiguation)                    |
| `durationMs` | integer | no                | duration in **milliseconds** (convert seconds × 1000)          |
| `addedAt`    | integer | no                | source playlist-added Unix timestamp in **seconds**            |
| `externalId` | string  | recommended       | namespaced source identifier, e.g. `"youtube:ID"`, `"isrc:..."` |
| `directPath` | string  | no                | local file path (e.g. from m3u); tried before text matching    |
| `comment`    | string  | no                | free-form note; displayed on the item and retained across edits |

\* `title` may be omitted only when `directPath` is present. A line carrying
neither `title` nor `directPath` is skipped.

Additional rules:

- Unknown keys are ignored.
- Use integer milliseconds. Finite positive numbers up to 365 days truncate
  toward zero. Trimmed positive integer strings are also accepted.
- `addedAt` accepts a JSON integer or numeric string. It must be a positive,
  integral Unix timestamp in seconds within the supported date range; missing,
  zero, negative, fractional, malformed, and out-of-range values are ignored.
  It represents when the source playlist received the item, not when muzaiten
  imports it. JSONL line order remains the canonical playlist ordinal.
- Leading and trailing whitespace in string values is trimmed.
- `externalId` should be namespaced (`source:id`) so it remains unambiguous across
  sources. Within a batch only the first entry for each nonempty ID survives.
  A new import starts with an empty set.

## Example

```jsonl
{"playlist":{"name":"Late Night 2019","comment":"from YouTube Takeout"}}
{"title":"Nightcall","artist":"Kavinsky","album":"OutRun","durationMs":258000,"externalId":"youtube:MV_3Dpw-BRY"}
{"title":"Resonance","artist":"HOME","durationMs":211000,"externalId":"youtube:8GW6sLrK40k","comment":"synthwave"}
{"directPath":"/mnt/music/HOME/Odyssey/01 Resonance.flac"}
```

See the [converter guide](../../tools/playlist-import/README.md) for source
formats, dates and YouTube requests.

# Radio

While a song is playing, choose **Radio > Start radio from current track**.
The song keeps playing from the same place and muzaiten fills the queue
from your library. Hover over a pick to see why it came up.

**Radio > Stop radio** keeps the songs already in the queue. To go back
to what you were playing before, open **Queue > Restore saved queue...**
and look for the queue saved when Radio started.

## Choose a starting point

- **Radio > Start artist radio** draws on several songs by an artist.
- **Radio > Play Rediscovery mix** brings back favorites you haven't
  played in a while.
- **Radio > Play Deep cuts mix** looks for less familiar album tracks.
- To mix recommendations into ordinary shuffle, cycle the shuffle
  control to **Radio**. Set the chance of a Radio pick with **Radio
  shuffle** in **Radio > Radio customization...**. It starts at 80%.

These choices use local music. An [extension](extensions.md) can supply
its own radio. For recommendations when the queue runs out, see
**Playback > Autoplay** and **Playback > Autoplay source**.

## Change what comes up

In **Radio > Radio customization...**, raise **Exploration** to hear
more unfamiliar music. For just this session, try **Radio > Adventurous
(this session)**. Use **Refresh** in the customization window for new picks.

Radio leaves room between songs by one artist and takes at most two songs
from an album. When your library is too small for that, it relaxes these
rules one at a time instead of running out of songs.

**Batch size** sets how many songs Radio adds at a time. **Refill threshold**
sets how many can be left when it starts looking for more. If your next
song takes a while to appear, raise the threshold.

**Anchor** applies to the next Radio you start. **Stay near the start**
keeps comparing picks with the song or artist you started from. **Drift
with what plays** lets the songs that play set the direction.

Radio uses genre, year, ratings and listening history. One or two stars make
a song less likely than no rating at all. For a closer match,
run [sound analysis](semantic-analysis.md). When both songs have compatible
measurements and sound comparisons, Radio uses tempo, energy and sound
similarity in place of genre tags. With incomplete analysis it falls back
to genre. You can still start Radio without downloading anything.

## Taste profiles

Open **Radio > Taste profile...** to see the artists, genres and songs
behind your recommendations. Use **Start radio** to play from that mix.
In **Exclusions**, choose a kind, type an artist, genre or track and
choose **Exclude**. **Remove** lets it back in. Excluding an artist also
leaves out songs that credit them next to someone else.
It also applies to a Radio that is playing. If you start the radio of an
excluded artist yourself, it opens with that artist. Other exclusions
still count for that first song.

On a Library song's menu, **Never pick in radio** keeps it out of Radio,
also as the first song of Artist Radio.
**Don't learn from this track** keeps your listening to that song from
influencing your taste profile.

A tuning profile sets how much each factor counts. Use **Duplicate** in
**Radio > Radio customization...** before experimenting with the weights.
A taste file describes what you listen to. It can reveal personal tastes
even without naming a single song. Use the [CLI](cli.md#radio-profiles)
to preview an import or share a taste file. The desktop's tuning controls
send the chosen path directly and don't preview the contents.

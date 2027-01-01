<p align="center"><picture>
  <source media="(max-width: 600px) and (prefers-color-scheme: dark)" srcset="docs/images/window-narrow-dark.webp">
  <source media="(max-width: 600px)" srcset="docs/images/window-narrow-light.webp">
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/window-dark.webp">
  <img src="docs/images/window-light.webp" alt="muzaiten, a Linux music player. A biwa sits beside the name. Below a low moon, the player shows OVERWERK’s albums while Nightwish plays. Waves lap at the bottom of the window.">
</picture></p>

## Search

Type in Latin letters to [search](docs/search.md) for song titles and artists’ names written in other scripts.

<p align="center"><picture>
  <source media="(max-width: 600px) and (prefers-color-scheme: dark)" srcset="docs/images/pairs-narrow-dark.svg">
  <source media="(max-width: 600px)" srcset="docs/images/pairs-narrow-light.svg">
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/pairs-dark.svg">
  <img src="docs/images/pairs-light.svg" width="840" alt="guo qian shan finds 過千山. sanshin no hana finds 三線の花. ak dan chil finds 악단광칠. lao duang duean finds ลาวดวงเดือน. milo mou kokkino finds Μήλο μου κόκκινο. ne lamai kalinu finds YAGODY’s «Не ламай калину».">
</picture></p>

You can leave out accents. Both `bjork` and `bjoerk` find Björk.

<p align="center"><picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/search-dark.webp">
  <img src="docs/images/search-light.webp" alt="A search typed one letter at a time. The list of matching songs changes with each keystroke.">
</picture></p>

## Radio

Start [Radio](docs/radio.md) from a song or an artist and muzaiten keeps playing music from your library. It uses genre and year along with your ratings and listening history. Hover over a song in the queue to see why Radio picked it.

<p align="center"><picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/radio-dark.webp">
  <img src="docs/images/radio-light.webp" alt="Radio starts with The Other Woman by Caro Emerald. Paloma Faith is next in the queue. A note beside one pick says it sounds similar and comes from a similar era.">
</picture></p>

Two songs tagged “rock” can have very little in common. For closer matches, let muzaiten compare the music itself. **Library > Audio analysis** measures tempo and energy. Install the [sound analysis add-on](docs/semantic-analysis.md) too, and Radio ignores genre tags whenever it has both kinds of analysis for the songs it’s comparing.

It all runs on your computer. The larger your library, the longer the analysis takes, but you can stop and pick up where you left off.

## History

muzaiten keeps your listening history on your computer. You can look up what you played last Saturday night even if you’ve never used a scrobbling service.

You can scrobble to Last.fm and ListenBrainz, or to your own ListenBrainz server. If you decide to start later, select past listens in **History** and send them too.

You can also import your full listening history from ListenBrainz and your play counts from Last.fm.

## Files

The library groups your music by artist and album, wherever you keep it. [Files](docs/umber.md) shows you the folders on disk.

<p align="center"><picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/files-dark.webp">
  <img src="docs/images/files-light.webp" alt="Files in Covers view. The Asteroids Galaxy Tour is selected in the folder tree, with a cover for each album folder on the right.">
</picture></p>

You can play a whole folder or queue individual songs without scanning anything into the library. Pin the folders you come back to often.

Your music stays where you put it. The only thing muzaiten [writes to a music file](docs/data-safety.md) is the star rating you give it.

## Playlists

<p align="center"><picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/playlists-dark.webp">
  <img src="docs/images/playlists-light.webp" alt="The playlist “as q eu mais ouso (2)” mixes classic rock and metal, including Dio, Tenacious D, Iron Maiden, Audioslave and Queen.">
</picture></p>

You can use muzaiten with just **Files** and the queue. If you like how the queue turned out, select the songs you want to keep. Right-click the selection and choose **Add selected to Playlist...**

When you play a [playlist](docs/playlists.md), you can change the order in the queue as you listen and decide afterwards whether to keep the changes.

You can save the track list and its order in an [MZT file](https://github.com/11xx/music-data). The playlist can point to songs on disk even if you never added them to the library.

## Install

muzaiten runs on Linux. On Arch, the AUR has [muzaiten-bin](https://aur.archlinux.org/packages/muzaiten-bin) for the latest release and [muzaiten-git](https://aur.archlinux.org/packages/muzaiten-git) for the development version.

To install in `~/.local` from source, run this in the project directory.

```sh
make build && make install
```

<a id="build"></a>
<details>
<summary>Build dependencies</summary>

You need C and C++26 compilers (tested with GCC 15 and 16), GNU Make, CMake 4, Ninja, Python 3 and pkg-config. Install the development packages for these libraries too.

- GStreamer 1.x (app, audio and pbutils), FFmpeg (avformat, avcodec and avutil), TagLib and Chromaprint
- SDL3, FreeType, HarfBuzz, Vulkan headers, libpng, libjpeg, libjxl and libjxl_threads
- SQLite, GLib, libsystemd, libsecret, libsodium, libcurl, utf8proc, zlib and zstd

[Other install locations and uninstalling](docs/distribution.md#installing-from-source-local)

</details>

Run `muzaiten gui`. Open **Files** to play something straight away, or choose **Library > Open library directory...** to scan your music.

For bit-perfect playback on supported hardware, choose **Bit-perfect** in [Audio output](docs/umber.md). This gives muzaiten exclusive use of the ALSA device.

## CLI

Run `muzaiten search` on its own to open [fzf](https://github.com/junegunn/fzf) over your whole library. Press **Enter** to queue a song or **Alt+Enter** to play it.

For scripts and automation, give `muzaiten search` a search term. It prints tab-separated results even when the player is closed. You can bind `muzaiten play-pause` to a key. Run `muzaiten --help` for the other [commands](docs/cli.md).

The [known issues](docs/known-issues.md) list what is not repaired yet, with a way around it where there is one.

## Licence

Public domain under the [Unlicense](UNLICENSE). The tables for reading Chinese characters have [their own terms](third_party/libfold/data/tables/han/NOTICE).

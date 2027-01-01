# Install muzaiten on Linux

On Arch, choose `muzaiten-bin` for a packaged release or `muzaiten-git`
to build from the development branch. Use your package manager for upgrades
and removal.

With [Nix](https://nixos.org/download/) on any distribution, run the
development version without installing it, or add it to your profile. The
package brings its own libraries. It ships without Last.fm credentials.

```sh
nix run github:11xx/muzaiten
nix profile add github:11xx/muzaiten
```

Both need the `nix-command` and `flakes` features of Nix.

## Installing from source (local)

You need C11 and C++26 compilers, GNU Make, CMake 4 or later, Ninja,
Python 3 and pkg-config. Install the development files for these libraries.

- GStreamer 1.x including app, audio and pbutils, GLib and GObject
- FFmpeg (libavformat, libavcodec and libavutil), TagLib and Chromaprint
- SDL3, FreeType, HarfBuzz, Vulkan headers, libpng, libjpeg, libjxl and libjxl_threads
- SQLite 3.37 or later, libsystemd, libsecret, libsodium 1.0.13 or later,
  libcurl, utf8proc, zlib and zstd

The default build includes its rendering stack. Optional dependencies
include Fontconfig, atspi-2 headers, json-c, PipeWire, WebP, TIFF and GIF.
Fontconfig lets the window use the fonts your system has, wherever they are.
Install GStreamer plugins for the music formats you play. The optional
[sound analysis add-on](semantic-analysis.md) also needs the ffmpeg command.

Run these commands from the project directory. The default install goes
under `~/.local` and needs no administrator privileges.

```sh
make build CMAKE_BUILD_TYPE=Release
make install
export PATH="$HOME/.local/bin:$PATH"
muzaiten gui
```

Keep that directory on your shell's PATH. To try a build before installing,
run `./build/muzaiten gui`. Both use your usual profile by default.

For a different location, use `make install PREFIX=/your/prefix` and add
its `bin` directory to PATH. For a system install use
`sudo make install PREFIX=/usr`. The two commands installed in `bin` are
`muzaiten` and `muzaiten-import`. The desktop, artwork signer, audio
verification module and a relative runtime link to the launcher go under
`libexec/muzaiten` by default. Keep them together when copying an install.

## Uninstall a local build

Keep the build directory. `make uninstall` deletes the files named in
`build/install_manifest.txt` for the **last** install from that build.
The paths are absolute. Changing PREFIX at removal time has no effect.
Use `sudo make uninstall` for a system install. Before replacing a manual
installation from a different build, uninstall it with its own manifest
so files unique to that build aren't left behind.

[Packaging and release checks](internals/releasing.md) cover distribution
archives, Last.fm build credentials and publishing.

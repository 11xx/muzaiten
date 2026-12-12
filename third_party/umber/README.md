# umber

C11 GPU renderer for Clay-style command lists, with a FreeType/HarfBuzz text engine, Vulkan 1.3
and WebAssembly/WebGPU backends, Slang shaders (precompiled to SPIR-V and WGSL), and an inspector
overlay extension.

Released into the public domain under the [Unlicense](UNLICENSE). Test fonts under `tests/fonts/` are
unmodified upstream releases under the SIL Open Font License 1.1 (`tests/fonts/SOURCE`).

## Versioning and compatibility

umber uses [PVP](https://pvp.haskell.org/) (`MAJOR.MINOR.PATCH.TWEAK`, currently `0.1.0.2`, exposed
as `UMBER_VERSION` in `include/umber.h`). It is a source-level C11 API and promises no stable ABI
yet. `src/backend.h` is an internal contract and not yet a promised public extension interface.

## Requirements

- C11 compiler (`cc` or `clang`) and `pkg-config`
- FreeType (`freetype2`) and HarfBuzz (`harfbuzz`) development packages
- Vulkan headers (`vulkan`) — `libvulkan.so.1` is loaded dynamically at run time and not linked
- Python 3 and `clang-format` for style and test checks
- Mesa lavapipe and the Khronos validation layer for the Vulkan tests
- A Vulkan CPU driver, such as lavapipe, for the offscreen example
- Wayland client and server development packages for the private compositor test
- Bubblewrap (`bwrap`) and Linux user/mount namespaces for the sandboxed Autopsy device-clock test in `make check`

## Build, test and install

```sh
make                          # build/libumber.a, build/libumber_inspector.a, build/umber.pc
make check                    # style check, sanitized text tests, Vulkan tests, example, install check
make check-clang              # strict build with clang (-Wcomma -Wenum-float-conversion -Werror)
make install PREFIX=/usr/local
```

Using `pkg-config` after install:

```sh
cc app.c $(pkg-config --cflags --static umber) $(pkg-config --static --libs umber) -o app
```

The standalone offscreen example is in [`examples/offscreen_ppm.c`](examples/offscreen_ppm.c).

## Shaders and WebAssembly / WebGPU

SPIR-V (`src/shaders.h`) and WGSL (`shaders/wgsl/`) are committed so ordinary builds need no shader
compiler. To verify or regenerate shaders with the pinned Slang release:

```sh
make check-shaders            # or ./shaders/generate.sh after editing shaders/*.slang
```

To build `libumber.a` and its text dependencies for `wasm32-wasi` (for use with
`web/umber-webgpu.mjs`, `web/wasi.mjs` and `shaders/wgsl/`):

```sh
./web/build.sh build/web
```

Both `shaders/pinned-slangc` and `web/pinned` pin exact releases by SHA-256 and store them in
`UMBER_TOOLS` (default `${XDG_CACHE_HOME:-$HOME/.cache}/umber`).

## Vendoring

Projects that vendor umber from source should pin an exact release tag and commit SHA (and record
file digests), copying `UNLICENSE`, `VERSION`, `CHANGELOG.md`, `DEVELOPMENT.md`, `README.md`,
`Makefile`, `umber.pc.in`, `include/`, `src/`, `shaders/`, `web/`, and `extensions/`.

## Documentation

Full architectural notes, rendering rules, recovery guarantees, and backend details live in
[`DEVELOPMENT.md`](DEVELOPMENT.md) and [`extensions/inspector/DEVELOPMENT.md`](extensions/inspector/DEVELOPMENT.md).

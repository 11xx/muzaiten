#!/usr/bin/env bash
# Builds umber for WebAssembly into OUT (default: build-web/ beside umber's sources): FreeType and
# HarfBuzz from their pinned sources and umber's core with its WebGPU backend, as static libraries
# for wasm32-wasi, compiled by the pinned wasi-sdk (web/pinned). A program links them into a reactor
# module:
#
#   "$(web/build.sh OUT)" ...   # prints the compiler, whose flags OUT/flags holds
#   CC -mexec-model=reactor $(cat OUT/flags) program.c OUT/libumber.a OUT/libharfbuzz.a OUT/libfreetype.a \
#      -lc++ -lc++abi -lsetjmp
#
# FreeType is configured as the native build's text is drawn with: light hinting through the
# autofitter, which reads HarfBuzz's coverage, the bytecode interpreter of hinting v40, and the
# TrueType, CFF and SFNT drivers alone. It reads colour glyphs kept as PNG, as emoji faces of fixed
# strikes keep them, through libpng and zlib, built from their pinned sources into FreeType's own
# library, and no compressed fonts (WOFF, gzip, bzip2, Brotli). FreeType's and HarfBuzz's libraries are kept in UMBER_WEB_LIBS (by
# default OUT), named by the pins and the flags they were made with and each written whole under a
# name of its own before it is named, so checkouts may share the directory and a build after the
# first compiles umber's own sources alone. Prints the compiler's path.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
umber=$(cd "$here/.." && pwd)
out=$(realpath -m "${1:-$umber/build-web}")
libs=$(realpath -m "${UMBER_WEB_LIBS:-$out}")
mkdir -p "$out" "$libs"
sdk=$("$here/pinned" wasi-sdk)
ft=$("$here/pinned" freetype)
hb=$("$here/pinned" harfbuzz)
zlib=$("$here/pinned" zlib)
png=$("$here/pinned" libpng)
cc=("$sdk/bin/clang" --sysroot="$sdk/share/wasi-sysroot" --target=wasm32-wasip1)
cxx=("$sdk/bin/clang++" --sysroot="$sdk/share/wasi-sysroot" --target=wasm32-wasip1)
# FreeType's rasteriser leaves a glyph too large for its pool by longjmp, which WebAssembly gives
# through its exception handling, and its headers ask for setjmp wherever they are included: the
# module links -lsetjmp, and runs where exception handling is offered
opt=(-O2 -ffp-contract=off -mllvm -wasm-enable-sjlj)
# Each source's directory is named as its release, umber's sources as umber/ and what OUT holds as
# build/, so a source file named in what is compiled, as an assertion names its own, gives no path of
# the machine that built it; and OUT/config, where FreeType's options are, as config/, which keeps the
# libraries the same bytes wherever OUT is
maps=(-ffile-prefix-map="$sdk"=wasi-sdk -ffile-prefix-map="$ft"=freetype -ffile-prefix-map="$hb"=harfbuzz
      -ffile-prefix-map="$zlib"=zlib -ffile-prefix-map="$png"=libpng)

# FreeType's options: its own, with HarfBuzz for the autofitter, error strings and the subpixel
# rendering the native build is configured with, libpng for colour glyphs kept as PNG, and without
# its own zlib, which only compressed fonts need
config=$out/config
mkdir -p "$config"
sed -e 's|^/\* #define FT_CONFIG_OPTION_USE_HARFBUZZ \*/|#define FT_CONFIG_OPTION_USE_HARFBUZZ|' \
    -e 's|^/\* #define FT_CONFIG_OPTION_SUBPIXEL_RENDERING \*/|#define FT_CONFIG_OPTION_SUBPIXEL_RENDERING|' \
    -e 's|^/\* #define FT_CONFIG_OPTION_ERROR_STRINGS \*/|#define FT_CONFIG_OPTION_ERROR_STRINGS|' \
    -e 's|^/\* #define FT_CONFIG_OPTION_USE_PNG \*/|#define FT_CONFIG_OPTION_USE_PNG|' \
    -e 's|^#define FT_CONFIG_OPTION_USE_ZLIB|/* #define FT_CONFIG_OPTION_USE_ZLIB */|' \
    -e 's|^#define FT_CONFIG_OPTION_USE_LZW|/* #define FT_CONFIG_OPTION_USE_LZW */|' \
    "$ft/include/freetype/config/ftoption.h" >"$config/umber-ftoption.h.new"
for wanted in FT_CONFIG_OPTION_USE_HARFBUZZ FT_CONFIG_OPTION_SUBPIXEL_RENDERING FT_CONFIG_OPTION_ERROR_STRINGS FT_CONFIG_OPTION_USE_PNG; do
  grep -q "^#define $wanted\$" "$config/umber-ftoption.h.new" || { echo "build.sh: FreeType's options name no $wanted" >&2; exit 1; }
done
mv "$config/umber-ftoption.h.new" "$config/umber-ftoption.h"
# libpng's build options, as it ships them for builds without its configure
cp "$png/scripts/pnglibconf.h.prebuilt" "$config/pnglibconf.h"
cat >"$config/umber-ftmodule.h" <<'MODULES'
FT_USE_MODULE( FT_Module_Class, autofit_module_class )
FT_USE_MODULE( FT_Driver_ClassRec, tt_driver_class )
FT_USE_MODULE( FT_Driver_ClassRec, cff_driver_class )
FT_USE_MODULE( FT_Module_Class, psaux_module_class )
FT_USE_MODULE( FT_Module_Class, psnames_module_class )
FT_USE_MODULE( FT_Module_Class, pshinter_module_class )
FT_USE_MODULE( FT_Module_Class, sfnt_module_class )
FT_USE_MODULE( FT_Renderer_Class, ft_smooth_renderer_class )
MODULES
pngdefs=(-DPNG_ARM_NEON_OPT=0 -DPNG_INTEL_SSE_OPT=0 -DPNG_MIPS_MSA_OPT=0 -DPNG_POWERPC_VSX_OPT=0)
pngflags=(-I"$config" -I"$png" -I"$zlib" "${pngdefs[@]}")
ftflags=(-I"$config" -I"$ft/include" -I"$png" -I"$zlib" "-DFT_CONFIG_OPTIONS_H=<umber-ftoption.h>" "-DFT_CONFIG_MODULES_H=<umber-ftmodule.h>")
hbflags=(-I"$hb/src" -DHAVE_FREETYPE=1 -DHB_NO_MT)

ft_sources=(base/ftsystem.c base/ftinit.c base/ftdebug.c base/ftbase.c base/ftbitmap.c base/ftglyph.c base/ftbbox.c
            base/ftmm.c autofit/autofit.c truetype/truetype.c cff/cff.c psaux/psaux.c psnames/psnames.c pshinter/pshinter.c
            sfnt/sfnt.c smooth/smooth.c)
zlib_sources=(adler32.c crc32.c inffast.c inflate.c inftrees.c zutil.c)
png_sources=(png.c pngerror.c pngget.c pngmem.c pngread.c pngrio.c pngrtran.c pngrutil.c pngset.c pngtrans.c)
hb_compile=(-fno-exceptions -fno-rtti -fno-threadsafe-statics)
# the libraries' name: what they are compiled from and with, wherever OUT is
libmaps=("${maps[@]}" -ffile-prefix-map="$config"=config)
stamp=$(printf '%s\n' "$sdk" "$ft" "$hb" "$zlib" "$png" "${opt[*]}" "${hbflags[*]}" "${pngdefs[*]}" "${ft_sources[*]}" \
          "${zlib_sources[*]}" "${png_sources[*]}" "${hb_compile[*]}" "${maps[*]}" "OUT/config=config" |
        cat - "$config/umber-ftoption.h" "$config/umber-ftmodule.h" "$config/pnglibconf.h" | sha256sum | cut -c1-12)
libft=$libs/libfreetype-$stamp.a
libhb=$libs/libharfbuzz-$stamp.a
if [[ ! -e $libft ]]; then
  objects=()
  mkdir -p "$out/freetype"
  for source in "${ft_sources[@]}"; do
    object=$out/freetype/${source//\//-}.o
    "${cc[@]}" "${opt[@]}" "${libmaps[@]}" -DFT2_BUILD_LIBRARY "${ftflags[@]}" "${hbflags[@]}" -c "$ft/src/$source" -o "$object"
    objects+=("$object")
  done
  # what it reads PNG glyphs through, in the same library, so a program links FreeType alone
  for source in "${zlib_sources[@]}"; do
    "${cc[@]}" "${opt[@]}" "${libmaps[@]}" -c "$zlib/$source" -o "$out/freetype/zlib-$source.o"
    objects+=("$out/freetype/zlib-$source.o")
  done
  for source in "${png_sources[@]}"; do
    "${cc[@]}" "${opt[@]}" "${libmaps[@]}" "${pngflags[@]}" -c "$png/$source" -o "$out/freetype/png-$source.o"
    objects+=("$out/freetype/png-$source.o")
  done
  "$sdk/bin/llvm-ar" rcs "$libft.$$.new" "${objects[@]}"
  mv "$libft.$$.new" "$libft"
fi
if [[ ! -e $libhb ]]; then
  "${cxx[@]}" "${opt[@]}" "${libmaps[@]}" "${hb_compile[@]}" "${ftflags[@]}" "${hbflags[@]}" \
    -c "$hb/src/harfbuzz.cc" -o "$out/harfbuzz.o"
  "$sdk/bin/llvm-ar" rcs "$libhb.$$.new" "$out/harfbuzz.o"
  mv "$libhb.$$.new" "$libhb"
fi
ln -sfn "$libft" "$out/libfreetype.a"
ln -sfn "$libhb" "$out/libharfbuzz.a"

flags=(--sysroot="$sdk/share/wasi-sysroot" --target=wasm32-wasip1 "${opt[@]}" "${maps[@]}" -ffile-prefix-map="$umber"=umber
       -ffile-prefix-map="$out"=build -I"$umber/include" -I"$umber/src" "${ftflags[@]}" "${hbflags[@]}")
mkdir -p "$out/umber"
umber_objects=()
for source in umber_base umber_uax29 lens_plan core text webgpu; do
  "${cc[@]}" "${opt[@]}" "${maps[@]}" -ffile-prefix-map="$umber"=umber -ffile-prefix-map="$out"=build -std=c11 -Wall -Wextra \
    -Wno-unused-parameter -Wno-missing-field-initializers -I"$umber/include" \
    -I"$umber/src" "${ftflags[@]}" "${hbflags[@]}" -c "$umber/src/$source.c" -o "$out/umber/$source.o"
  umber_objects+=("$out/umber/$source.o")
done
"$sdk/bin/llvm-ar" rcs "$out/libumber.a" "${umber_objects[@]}"
printf '%s\n' "${flags[@]}" >"$out/flags"
echo "$sdk/bin/clang"

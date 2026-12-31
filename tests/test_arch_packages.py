"""The Arch recipes name the libraries that the programs load."""
from pathlib import Path
import re
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
RECIPES = ROOT / "packaging/aur"
PROGRAMS = [Path(argument) for argument in sys.argv[1:]]

# Arch package for each library, by the name before ".so".
PACKAGES = {
    "libSDL3": "sdl3",
    "libavcodec": "ffmpeg",
    "libavformat": "ffmpeg",
    "libavutil": "ffmpeg",
    "libchromaprint": "chromaprint",
    "libcurl": "curl",
    "libfontconfig": "fontconfig",
    "libfreetype": "freetype2",
    "libgif": "giflib",
    "libglib-2.0": "glib2",
    "libgobject-2.0": "glib2",
    "libgio-2.0": "glib2",
    "libgstapp-1.0": "gst-plugins-base-libs",
    "libgstaudio-1.0": "gst-plugins-base-libs",
    "libgstpbutils-1.0": "gst-plugins-base-libs",
    "libgstbase-1.0": "gstreamer",
    "libgstreamer-1.0": "gstreamer",
    "libgstvideo-1.0": "gst-plugins-base-libs",
    "libharfbuzz": "harfbuzz",
    "libjpeg": "libjpeg-turbo",
    "libjson-c": "json-c",
    "libjxl": "libjxl",
    "libjxl_threads": "libjxl",
    "libmimalloc": "mimalloc",
    "libpipewire-0.3": "libpipewire",
    "libpng16": "libpng",
    "libsecret-1": "libsecret",
    "libsodium": "libsodium",
    "libsqlite3": "sqlite",
    "libsystemd": "systemd-libs",
    "libtag": "taglib",
    "libtiff": "libtiff",
    "libutf8proc": "libutf8proc",
    "libwebp": "libwebp",
    "libz": "zlib",
    "libzstd": "zstd",
}
# The compiler runtime and C library belong to every Arch system. The others
# come only from a sanitizer build or an allocator the packages do not select.
IGNORED = {"libc", "libdl", "libgcc_s", "libm", "libpthread", "libstdc++", "ld-linux-x86-64",
           "libasan", "libubsan", "libjemalloc"}
# Opened by name when first needed, so they are missing from the ELF headers.
LOADED_LATER = {"libchromaprint", "libjxl", "libjxl_threads"}


def recipe(path):
    """Read a recipe the way makepkg does."""
    fields = ("pkgver", "pkgrel", "epoch", "depends", "makedepends", "optdepends", "license")
    script = 'CARCH=x86_64; source "$1"; for name in ' + " ".join(fields) + \
        '; do declare -n field=$name; for value in "${field[@]}"; do printf "%s = %s\\n" "$name" "$value"; done; done'
    lines = subprocess.check_output(["bash", "-c", script, "recipe", str(path)], text=True).splitlines()
    return {name: sorted(line.split(" = ", 1)[1] for line in lines if line.startswith(name + " = "))
            for name in fields}


def summary(path):
    lines = [line.strip() for line in path.read_text().splitlines()]
    return {name: sorted(line.split(" = ", 1)[1] for line in lines if line.startswith(name + " = "))
            for name in ("pkgver", "pkgrel", "epoch", "depends", "makedepends", "optdepends", "license")}


def linked_packages():
    needed = set()
    for program in PROGRAMS:
        headers = subprocess.check_output(["readelf", "-d", str(program)], text=True)
        needed |= {name.split(".so")[0] for name in re.findall(r"\(NEEDED\).*\[(.*)\]", headers)}
    return {PACKAGES[library] for library in (needed | LOADED_LATER) - IGNORED}


class ArchPackagesTest(unittest.TestCase):
    def test_summaries_match_the_recipes(self):
        for path in sorted(RECIPES.glob("*/PKGBUILD")):
            with self.subTest(path.parent.name):
                self.assertEqual(summary(path.with_name(".SRCINFO")), recipe(path))

    def test_source_builds_depend_on_every_library(self):
        self.assertTrue(PROGRAMS, "expected the built programs as arguments")
        generated = re.search(r"^depends=\((.*)\)$", (ROOT / "packaging/build-release.sh").read_text(), re.M)
        declared = {
            "muzaiten-git": set(recipe(RECIPES / "muzaiten-git/PKGBUILD")["depends"]),
            "build-release.sh": set(generated.group(1).replace("'", "").split()),
        }
        for name, depends in declared.items():
            with self.subTest(name):
                self.assertEqual(linked_packages() - depends, set(), "linked but not declared")
                self.assertEqual(depends - set(PACKAGES.values()) - {"python"}, set(), "declared but not used")


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1])

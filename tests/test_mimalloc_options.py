"""The allocator setup compiles with either mimalloc name for the purge size."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CMAKE, CC, CXX = sys.argv[1:4]

PROJECT = f"""
cmake_minimum_required(VERSION 4.0)
project(mimalloc_options LANGUAGES C CXX)
include("{ROOT}/cmake/MimallocOptions.cmake")
muzaiten_mimalloc_definitions(definitions "${{version}}" "${{CMAKE_SOURCE_DIR}}")
add_library(tuning STATIC "{ROOT}/src/core/AllocatorTuning.cpp")
target_include_directories(tuning PRIVATE "${{CMAKE_SOURCE_DIR}}" "{ROOT}/src")
target_compile_features(tuning PRIVATE cxx_std_26)
target_compile_definitions(tuning PRIVATE MUZAITEN_HAVE_MIMALLOC=1 ${{definitions}})
"""

HEADER = """
#pragma once
#define MI_MALLOC_VERSION %d
#ifdef __cplusplus
extern "C" {
#endif
typedef enum mi_option_e { mi_option_purge_delay, mi_option_purge_decommits, mi_option_allow_thp%s } mi_option_t;
void mi_option_set(mi_option_t option, long value);
void mi_option_set_default(mi_option_t option, long value);
void mi_collect(bool force);
#ifdef __cplusplus
}
#endif
"""


class MimallocOptionsTest(unittest.TestCase):
    def build(self, root, version, option):
        (root / "mimalloc.h").write_text("#include <stdbool.h>\n" + HEADER % (version, option))
        steps = ([CMAKE, "-S", root, "-B", root / "build", f"-Dversion={version}",
                  f"-DCMAKE_C_COMPILER={CC}", f"-DCMAKE_CXX_COMPILER={CXX}"],
                 [CMAKE, "--build", root / "build"])
        for step in steps:
            result = subprocess.run(step, text=True, capture_output=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_both_names_and_an_upgrade_between_them(self):
        with tempfile.TemporaryDirectory(prefix="muzaiten-mimalloc-") as scratch:
            root = Path(scratch)
            (root / "CMakeLists.txt").write_text(PROJECT)
            self.build(root, 20204, "")
            self.build(root, 30300, ", mi_option_arena_purge_min_size")
            self.build(root, 30505, ", mi_option_minimal_purge_size")


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1])

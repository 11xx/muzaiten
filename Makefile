.DEFAULT_GOAL := help

# GNU Make forwards command-line assignments to child processes in MAKEFLAGS.
lastfm_argument = $(and $(filter command,$(origin $(1))),$(value $(1)))
ifneq ($(strip $(call lastfm_argument,MUZAITEN_LASTFM_API_KEY) $(call lastfm_argument,MUZAITEN_LASTFM_SHARED_SECRET)),)
$(error Supply Last.fm build credentials through the environment or .env)
endif

# A caller can disable embedding even when .env contains maintainer defaults.
ifeq ($(origin MUZAITEN_LASTFM_API_KEY),environment)
override MUZAITEN_LASTFM_API_KEY := $(value MUZAITEN_LASTFM_API_KEY)
endif
ifeq ($(origin MUZAITEN_LASTFM_SHARED_SECRET),environment)
override MUZAITEN_LASTFM_SHARED_SECRET := $(value MUZAITEN_LASTFM_SHARED_SECRET)
endif
-include .env

# packaging/build-release.sh reads .env with a shell, which drops the quotes
# around a value. Make keeps them as part of it.
unquote = $(patsubst "%",%,$(patsubst '%',%,$(strip $(1))))
ifeq ($(origin MUZAITEN_LASTFM_API_KEY),file)
MUZAITEN_LASTFM_API_KEY := $(call unquote,$(MUZAITEN_LASTFM_API_KEY))
endif
ifeq ($(origin MUZAITEN_LASTFM_SHARED_SECRET),file)
MUZAITEN_LASTFM_SHARED_SECRET := $(call unquote,$(MUZAITEN_LASTFM_SHARED_SECRET))
endif

# Targets share one build directory, so -j must not run them side by side.
# CMake chooses the number of compile jobs itself.
.NOTPARALLEL:

.PHONY: help configure build build-release seed-build rebuild prepare-landing test test-all test-asan test-release try-out smoke run dev install uninstall clean distclean

BUILD_DIR                  ?= build
RELEASE_BUILD_DIR          ?= build-release
ASAN_BUILD_DIR             ?= build-asan
ASAN_JOBS                  ?= 2
TEST_JOBS                  ?= $(default_landing_parallel)
CTEST_REGEX                ?=
ASAN_OPTIONS               ?= detect_leaks=0:halt_on_error=1:detect_stack_use_after_return=1
UBSAN_OPTIONS              ?= print_stacktrace=1:halt_on_error=1
CMAKE                      ?= cmake
CTEST                      ?= ctest
CMAKE_GENERATOR            ?= Ninja
# An empty build type means no optimization flags at all in CMake (DSP ~10x
# slower than Release). RelWithDebInfo defaults to MUZAITEN_FAST_DEV=ON (-O1 -g1
# for general C++ while keeping DSP, search, and C11 Umber renderer targets
# optimized); use `make build-release` for shipping Release builds or
# `CMAKE_BUILD_TYPE=Debug` when chasing a bug.
CMAKE_BUILD_TYPE           ?= RelWithDebInfo
ifeq ($(CMAKE_BUILD_TYPE),RelWithDebInfo)
MUZAITEN_FAST_DEV          ?= ON
else
MUZAITEN_FAST_DEV          ?= OFF
endif
BUILD_TESTING              ?= OFF
# User-space by default: a plain `make install` lands in ~/.local (no sudo).
# Override for a system install: `make install PREFIX=/usr` (run with sudo).
PREFIX                     ?= $(HOME)/.local
# Ninja is "ninja" on Arch/Debian and "ninja-build" on Fedora; detect either.
NINJA                      ?= $(shell command -v ninja 2>/dev/null || command -v ninja-build 2>/dev/null)
# Fast linker, auto-detected and a no-op when absent: the relink after every edit
# is the bulk of an incremental build, and mold/lld cut it ~5x. Override: `LINKER_TYPE=`.
LINKER_TYPE                ?= $(if $(shell command -v mold 2>/dev/null),MOLD,$(if $(shell command -v ld.lld 2>/dev/null),LLD,))
# Compiler cache, auto-detected and a no-op when absent. ccache's base_dir is
# this checkout, so paths are hashed relative to it and the main checkout and
# every git worktree share one cache: a new worktree compiles only the files its
# branch changed. Override: `COMPILER_CACHE=`.
COMPILER_CACHE             ?= $(shell command -v ccache 2>/dev/null)
# A seed cache stores file-clonable ccache objects. A fresh configure in each
# checkout resolves local paths, private headers, flags and generated sources.
seed_cache = $(abspath $(BUILD_DIR))/.seed-ccache
cache_options = base_dir=$(CURDIR);sloppiness=pch_defines,time_macros$(if $(wildcard $(seed_cache)/.),;cache_dir=$(seed_cache);file_clone=true;hard_link=false)
# Default parallelism for prepare-landing: half of available CPUs, clamped to
# [2, 8], while honoring any caller-supplied CMAKE_BUILD_PARALLEL_LEVEL.
default_landing_parallel = $(shell n=$$(nproc 2>/dev/null || echo 4); p=$$((n / 2)); [ $$p -lt 2 ] && p=2; [ $$p -gt 8 ] && p=8; echo $$p)
MUZAITEN_LASTFM_API_KEY    ?=
MUZAITEN_LASTFM_SHARED_SECRET ?=
APP := $(abspath $(BUILD_DIR))/muzaiten

help:
	@printf '%s\n' \
		'Targets:' \
		'  make configure  Configure the CMake build directory' \
		'  make build      Configure and build the project (dev-first RelWithDebInfo)' \
		'  make build-release  Configure and build an optimized Release build in $(RELEASE_BUILD_DIR)' \
		'  make seed-build [FROM=build-path]  Build a reusable seed or start from one' \
		'  make test       Prepare and verify the landing witnesses' \
		'  make test-all   Build and run all retained CTests' \
		'  make test-asan  Build and run CTests under ASan+UBSan in $(ASAN_BUILD_DIR)' \
		'  make try-out    Use the player as a listener would, with generated songs' \
		'  make test-release  Verify package, compatibility, and file-publication checks' \
		'  make smoke      Start the existing build offscreen with a private profile' \
		'  make run        Launch the existing build with --verbose (XDG dirs)' \
		'  make dev        Build and launch with isolated ./dev-state (MUZAITEN_DEV_STATE)' \
		'  make install    Install the existing build (user-space ~/.local by default)' \
		'  make uninstall  Remove a prior install (reads $(BUILD_DIR)/install_manifest.txt)' \
		'  make clean      Remove build outputs from $(BUILD_DIR)' \
		'  make distclean  Alias for clean' \
		'' \
		'Variables (override on command line or in .env):' \
		'  BUILD_DIR=build-archlinux' \
		'  CMAKE_GENERATOR=Ninja' \
		'  CMAKE_BUILD_TYPE=Release' \
		'  PREFIX=/usr            (install prefix; default ~/.local, no sudo)' \
		'  MUZAITEN_PCH=ON|OFF    (shared C++26 precompiled header; default ON)' \
		'  MUZAITEN_UNITY_BUILD=ON|OFF  (curated Unity build for fast cold builds; default OFF)' \
		'  MUZAITEN_FAST_DEV=ON|OFF     (RelWithDebInfo -O1 -g1 dev preset; default ON for RelWithDebInfo)' \
		'  RELEASE_BUILD_DIR=build-release  (separate build directory for make build-release)' \
		'  ASAN_BUILD_DIR=build-asan    (separate build directory for make test-asan)' \
		'  TEST_JOBS=4                  (CTest parallelism for make test-all)' \
		'  ASAN_JOBS=2                  (CTest parallelism for make test-asan)' \
		'  CTEST_REGEX=...              (optional test filter regex for make test-asan)' \
		'  MUZAITEN_LASTFM_API_KEY=...     (set in .env or environment; passed via env, not CMake cache)' \
		'  MUZAITEN_LASTFM_SHARED_SECRET=...'

# Every goal that builds configures for itself. As a shared prerequisite the step
# would run once per make call, so `make build test` would test a build without
# tests.
define configure_build
	@if [ -f "$(BUILD_DIR)/CMakeCache.txt" ]; then \
		prog=$$(sed -n 's/^CMAKE_MAKE_PROGRAM:[^=]*=//p' "$(BUILD_DIR)/CMakeCache.txt"); \
		if [ -n "$$prog" ] && [ ! -x "$$prog" ]; then \
			echo "Stale CMake cache (build program '$$prog' not found here); reconfiguring from scratch."; \
			rm -rf "$(BUILD_DIR)/CMakeCache.txt" "$(BUILD_DIR)/CMakeFiles"; \
		fi; \
	fi
	@printf '%s\n' "Configuring $(BUILD_DIR) with $(CMAKE_GENERATOR)"
	@$(CMAKE) -S . -B $(BUILD_DIR) -G $(CMAKE_GENERATOR) \
		-DBUILD_TESTING=$(BUILD_TESTING) \
		$(if $(NINJA),-DCMAKE_MAKE_PROGRAM="$(NINJA)") \
		$(if $(CMAKE_BUILD_TYPE),-DCMAKE_BUILD_TYPE="$(CMAKE_BUILD_TYPE)") \
		$(if $(LINKER_TYPE),-DCMAKE_LINKER_TYPE="$(LINKER_TYPE)") \
		$(if $(MUZAITEN_PCH),-DMUZAITEN_PCH="$(MUZAITEN_PCH)") \
		$(if $(MUZAITEN_UNITY_BUILD),-DMUZAITEN_UNITY_BUILD="$(MUZAITEN_UNITY_BUILD)") \
		$(if $(MUZAITEN_FAST_DEV),-DMUZAITEN_FAST_DEV="$(MUZAITEN_FAST_DEV)") \
		$(if $(MUZAITEN_SANITIZERS),-DMUZAITEN_SANITIZERS="$(MUZAITEN_SANITIZERS)") \
		$(if $(MUZAITEN_ALLOCATOR),-DMUZAITEN_ALLOCATOR="$(MUZAITEN_ALLOCATOR)") \
		-DCMAKE_C_COMPILER_LAUNCHER="$(if $(COMPILER_CACHE),$(COMPILER_CACHE);$(cache_options))" \
		-DCMAKE_CXX_COMPILER_LAUNCHER="$(if $(COMPILER_CACHE),$(COMPILER_CACHE);$(cache_options))"
endef

configure build prepare-landing: export MUZAITEN_LASTFM_API_KEY ?=
configure build prepare-landing: export MUZAITEN_LASTFM_SHARED_SECRET ?=
configure:
	$(configure_build)

# Configure leaves a marker behind when the compiler, Qt, or a packaged
# dependency differs from the recorded fingerprint; the objects may predate
# the corresponding headers, so only a from-scratch recompile is trustworthy.
prepare-landing: override BUILD_TESTING := ON
prepare-landing: BUILD_TARGETS := --target landing-inputs
prepare-landing: override MUZAITEN_LASTFM_API_KEY :=
prepare-landing: override MUZAITEN_LASTFM_SHARED_SECRET :=
prepare-landing: export CMAKE_BUILD_PARALLEL_LEVEL ?= $(default_landing_parallel)
build prepare-landing:
	$(configure_build)
	@if [ -f "$(BUILD_DIR)/toolchain-changed.stamp" ]; then \
		rm -f "$(BUILD_DIR)/toolchain-changed.stamp"; \
		env -u MUZAITEN_LASTFM_API_KEY -u MUZAITEN_LASTFM_SHARED_SECRET \
			$(CMAKE) --build $(BUILD_DIR) --clean-first $(BUILD_TARGETS); \
	else \
		env -u MUZAITEN_LASTFM_API_KEY -u MUZAITEN_LASTFM_SHARED_SECRET \
			$(CMAKE) --build $(BUILD_DIR) $(BUILD_TARGETS); \
	fi

build-release:
	@$(MAKE) --no-print-directory build \
		BUILD_DIR="$(RELEASE_BUILD_DIR)" \
		CMAKE_BUILD_TYPE=Release \
		MUZAITEN_FAST_DEV=OFF \
		BUILD_TESTING=OFF

seed-build: export MUZAITEN_SEED_COMPILER_CACHE := $(COMPILER_CACHE)
seed-build:
	@python3 tools/seed-build prepare "$(BUILD_DIR)" $(if $(FROM),"$(FROM)")
	@$(MAKE) build BUILD_TESTING=ON
	@python3 tools/seed-build share "$(BUILD_DIR)" $(if $(FROM),"$(FROM)")

rebuild: clean build

test: prepare-landing
	tools/test-session "$(BUILD_DIR)" python3 -IB tools/check-landing.py "$(BUILD_DIR)"

# What a listener would try by hand, with generated songs. GST_PLUGIN_PATH may
# name a folder with the PipeWire plugin when the system has none.
try-out:
	@$(MAKE) --no-print-directory build BUILD_TESTING=ON
	tools/test-session "$(BUILD_DIR)" $(CTEST) --test-dir "$(BUILD_DIR)" -L '^listener$$' -j"$(TEST_JOBS)" --no-tests=error --output-on-failure

test-release:
	@$(MAKE) --no-print-directory build BUILD_TESTING=ON
	tools/test-session "$(BUILD_DIR)" $(CTEST) --test-dir "$(BUILD_DIR)" -L '^publication$$' -j1 --no-tests=error --output-on-failure

# Checks marked RUN_SERIAL measure real time or claim a shared name. CTest runs
# them alone, after the others.
test-all:
	@$(MAKE) --no-print-directory build BUILD_TESTING=ON
	tools/test-session "$(BUILD_DIR)" $(CTEST) --test-dir "$(BUILD_DIR)" -j"$(TEST_JOBS)" --no-tests=error --output-on-failure

test-asan:
	@$(MAKE) --no-print-directory build \
		BUILD_DIR="$(ASAN_BUILD_DIR)" \
		BUILD_TESTING=ON \
		MUZAITEN_SANITIZERS=ON \
		MUZAITEN_ALLOCATOR=SYSTEM
	tools/test-session "$(ASAN_BUILD_DIR)" env \
		ASAN_OPTIONS="$(ASAN_OPTIONS)" \
		UBSAN_OPTIONS="$(UBSAN_OPTIONS)" \
		$(CTEST) --test-dir "$(ASAN_BUILD_DIR)" \
		-LE '^no-sanitizer$$' \
		$(if $(CTEST_REGEX),-R "$(CTEST_REGEX)") \
		-j"$(ASAN_JOBS)" --no-tests=error --output-on-failure

smoke:
	tools/test-session "$(BUILD_DIR)" env SDL_VIDEO_DRIVER=offscreen SDL_AUDIO_DRIVER=dummy \
		timeout 2s "$(abspath $(APP))" gui; \
	status=$$?; \
	if [ $$status -ne 0 ] && [ $$status -ne 124 ]; then \
		exit $$status; \
	fi

run:
	$(APP) gui --verbose

# Dev launcher: MUZAITEN_DEV_STATE points all dirs at ./dev-state (CWD-relative),
# so data/state/cache are isolated in the repo and shared across every build dir.
dev: build
	env -u MUZAITEN_LASTFM_API_KEY -u MUZAITEN_LASTFM_SHARED_SECRET MUZAITEN_DEV_STATE=1 $(APP) gui --verbose

# Installs the existing build. Run `make build` (optionally with
# CMAKE_BUILD_TYPE=Release) first. Defaults to the user-space ~/.local prefix
# (no sudo); pass PREFIX=/usr (with sudo) for a system-wide install.
install:
	$(CMAKE) --install $(BUILD_DIR) $(if $(PREFIX),--prefix "$(PREFIX)")

# Reverses the last `make install` from this build dir by deleting the files it
# recorded in install_manifest.txt. Prefix-agnostic: it cleans whatever prefix
# that install used, so `make uninstall` undoes `make install` regardless of the
# PREFIX you chose. Use sudo if you installed to a system prefix like /usr.
uninstall:
	@if [ ! -f "$(BUILD_DIR)/cmake_uninstall.cmake" ]; then \
		echo "No configured build in '$(BUILD_DIR)'; run 'make build' first."; exit 1; \
	fi
	$(CMAKE) -P "$(BUILD_DIR)/cmake_uninstall.cmake"

clean:
	rm -rf $(BUILD_DIR)

distclean: clean

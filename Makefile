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

.PHONY: help configure build seed-build rebuild prepare-landing test test-all test-release smoke run dev demo-screens install uninstall clean distclean

BUILD_DIR                  ?= build
CMAKE                      ?= cmake
CTEST                      ?= ctest
CMAKE_GENERATOR            ?= Ninja
# An empty build type means NO optimization flags at all in CMake — dev
# builds and every benchmark run against them were silently -O0 (DSP ~10x
# slower than the shipped Release binary). RelWithDebInfo keeps -O2 with
# debug info; override with CMAKE_BUILD_TYPE=Debug when chasing a bug.
CMAKE_BUILD_TYPE           ?= RelWithDebInfo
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
QT_QPA_PLATFORM            ?= offscreen
MUZAITEN_LASTFM_API_KEY    ?=
MUZAITEN_LASTFM_SHARED_SECRET ?=
APP := $(BUILD_DIR)/muzaiten
DEMO_SCREEN_DIR            ?= $(CURDIR)/demo-screens
DEMO_THEMES                ?= light dark
DEMO_SIZE                  ?= 1440x900
DEMO_SEARCH                ?=
DEMO_SEARCH_VIDEO          ?= 1
DEMO_SEARCH_DELAY_MS       ?= 120
DEMO_ARTIST                ?=
DEMO_ALBUM                 ?=
DEMO_LIBRARY_ARTIST        ?= $(DEMO_ARTIST)
DEMO_LIBRARY_ALBUM         ?= $(DEMO_ALBUM)
DEMO_LIBRARY_TRACK         ?=
DEMO_QUEUE_TRACK           ?=
DEMO_PLAYLIST_NAME         ?=
DEMO_PLAYLIST_TRACK        ?=
DEMO_FILE_EXPLORER_LIBRARY_PATH  ?=
DEMO_FILE_EXPLORER_LIBRARY_TRACK ?=
DEMO_FILE_EXPLORER_SYSTEM_PATH   ?=
DEMO_FILE_EXPLORER_SYSTEM_TRACK  ?=
DEMO_NOW_PLAYING           ?=
DEMO_NOW_PLAYING_STATE     ?= paused
DEMO_NOW_PLAYING_POSITION  ?= 0.6667
DEMO_OPTIMIZE_PNG          ?= 1
DEMO_PNG_LOSSY             ?= 1
DEMO_PNG_QUANTIZER         ?= pngquant
DEMO_PNG_QUANTIZER_FLAGS   ?= --force --skip-if-larger --ext .png --strip --speed 1 --quality 0-90
DEMO_PNG_OPTIMIZER         ?= oxipng
DEMO_PNG_OPTIMIZER_FLAGS   ?= -o 4 --strip safe

help:
	@printf '%s\n' \
		'Targets:' \
		'  make configure  Configure the CMake build directory' \
		'  make build      Configure and build the project' \
		'  make seed-build [FROM=build-path]  Build a reusable seed or start from one' \
		'  make test       Prepare and verify the landing witnesses' \
		'  make test-all   Build and run all retained CTests' \
		'  make test-release  Verify package, compatibility, and file-publication checks' \
		'  make smoke      Run the existing build offscreen as a startup smoke test' \
		'  make run        Launch the existing build with --verbose (XDG dirs)' \
		'  make dev        Build and launch with isolated ./dev-state (MUZAITEN_DEV_STATE)' \
		'  make demo-screens Capture historical Qt screenshots/video from a temp XDG data copy' \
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
		'  DEMO_SCREEN_DIR=demo-screens' \
		'  DEMO_THEMES="light dark"  (space- or comma-separated)' \
		'  DEMO_SIZE=1440x900' \
		'  DEMO_SEARCH="artist:example"' \
		'  DEMO_SEARCH_VIDEO=1' \
		'  DEMO_SEARCH_DELAY_MS=120' \
		'  DEMO_LIBRARY_ARTIST="Rainbow" (DEMO_ARTIST alias)' \
		'  DEMO_LIBRARY_ALBUM="Rising" (DEMO_ALBUM alias)' \
		'  DEMO_LIBRARY_TRACK="rainbow stargazer"' \
		'  DEMO_QUEUE_TRACK="nightwish greatest show"' \
		'  DEMO_PLAYLIST_NAME="Favorites"' \
		'  DEMO_PLAYLIST_TRACK="Stargazer"' \
		'  DEMO_FILE_EXPLORER_LIBRARY_PATH="/path/to/library/album"' \
		'  DEMO_FILE_EXPLORER_LIBRARY_TRACK="rainbow stargazer"' \
		'  DEMO_FILE_EXPLORER_SYSTEM_PATH="/path/to/music"' \
		'  DEMO_FILE_EXPLORER_SYSTEM_TRACK="rainbow stargazer"' \
		'  DEMO_NOW_PLAYING="stargazer rainbow"' \
		'  DEMO_NOW_PLAYING_STATE=paused' \
		'  DEMO_NOW_PLAYING_POSITION=0.6667' \
		'  DEMO_OPTIMIZE_PNG=1' \
		'  DEMO_PNG_LOSSY=1' \
		'  DEMO_PNG_QUANTIZER=pngquant' \
		'  DEMO_PNG_QUANTIZER_FLAGS="--force --skip-if-larger --ext .png --strip --speed 1 --quality 0-90"' \
		'  DEMO_PNG_OPTIMIZER=oxipng' \
		'  DEMO_PNG_OPTIMIZER_FLAGS="-o 4 --strip safe"' \
		'  MUZAITEN_LASTFM_API_KEY=...     (set in .env or environment; passed via env, not CMake cache)' \
		'  MUZAITEN_LASTFM_SHARED_SECRET=...'

configure: export MUZAITEN_LASTFM_API_KEY ?=
configure: export MUZAITEN_LASTFM_SHARED_SECRET ?=
configure:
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
		-DCMAKE_C_COMPILER_LAUNCHER="$(if $(COMPILER_CACHE),$(COMPILER_CACHE);$(cache_options))" \
		-DCMAKE_CXX_COMPILER_LAUNCHER="$(if $(COMPILER_CACHE),$(COMPILER_CACHE);$(cache_options))"

# Configure leaves a marker behind when the compiler, Qt, or a packaged
# dependency differs from the recorded fingerprint; the objects may predate
# the corresponding headers, so only a from-scratch recompile is trustworthy.
prepare-landing: override BUILD_TESTING := ON
prepare-landing: BUILD_TARGETS := --target landing-inputs
prepare-landing: override MUZAITEN_LASTFM_API_KEY :=
prepare-landing: override MUZAITEN_LASTFM_SHARED_SECRET :=
prepare-landing: export CMAKE_BUILD_PARALLEL_LEVEL ?= $(default_landing_parallel)
build prepare-landing: configure
	@if [ -f "$(BUILD_DIR)/toolchain-changed.stamp" ]; then \
		rm -f "$(BUILD_DIR)/toolchain-changed.stamp"; \
		env -u MUZAITEN_LASTFM_API_KEY -u MUZAITEN_LASTFM_SHARED_SECRET \
			$(CMAKE) --build $(BUILD_DIR) --clean-first $(BUILD_TARGETS); \
	else \
		env -u MUZAITEN_LASTFM_API_KEY -u MUZAITEN_LASTFM_SHARED_SECRET \
			$(CMAKE) --build $(BUILD_DIR) $(BUILD_TARGETS); \
	fi

seed-build: export MUZAITEN_SEED_COMPILER_CACHE := $(COMPILER_CACHE)
seed-build:
	@python3 tools/seed-build prepare "$(BUILD_DIR)" $(if $(FROM),"$(FROM)")
	@$(MAKE) build BUILD_TESTING=ON
	@python3 tools/seed-build share "$(BUILD_DIR)" $(if $(FROM),"$(FROM)")

rebuild: clean build

test: prepare-landing
	tools/test-session "$(BUILD_DIR)" python3 -IB tools/check-landing.py "$(BUILD_DIR)"

test-all test-release: override BUILD_TESTING := ON
test-all test-release: build

test-release:
	tools/test-session "$(BUILD_DIR)" $(CTEST) --test-dir "$(BUILD_DIR)" -L '^publication$$' -j1 --no-tests=error --output-on-failure

test-all:
	tools/test-session "$(BUILD_DIR)" $(CTEST) --test-dir "$(BUILD_DIR)" -j1 --no-tests=error --output-on-failure

smoke:
	timeout 2s env QT_QPA_PLATFORM=$(QT_QPA_PLATFORM) ./$(APP) gui; \
	status=$$?; \
	if [ $$status -ne 0 ] && [ $$status -ne 124 ]; then \
		exit $$status; \
	fi

run:
	./$(APP) gui --verbose

# Dev launcher: MUZAITEN_DEV_STATE points all dirs at ./dev-state (CWD-relative),
# so data/state/cache are isolated in the repo and shared across every build dir.
dev: build
	env -u MUZAITEN_LASTFM_API_KEY -u MUZAITEN_LASTFM_SHARED_SECRET MUZAITEN_DEV_STATE=1 ./$(APP) gui --verbose

# Captures still PNGs plus an animated PNG (02-search.png, an APNG) for the search
# demo. The runner detects APNG chunks and optimizes only static images, since
# still-image optimizers can flatten animations to their first frame.
demo-screens: override BUILD_TESTING := ON
demo-screens: build
	@env -u MUZAITEN_LASTFM_API_KEY -u MUZAITEN_LASTFM_SHARED_SECRET \
		MUZAITEN_DEMO_THEMES="$(DEMO_THEMES)" \
		DEMO_OPTIMIZE_PNG="$(DEMO_OPTIMIZE_PNG)" DEMO_PNG_LOSSY="$(DEMO_PNG_LOSSY)" \
		DEMO_PNG_QUANTIZER="$(DEMO_PNG_QUANTIZER)" DEMO_PNG_QUANTIZER_FLAGS="$(DEMO_PNG_QUANTIZER_FLAGS)" \
		DEMO_PNG_OPTIMIZER="$(DEMO_PNG_OPTIMIZER)" DEMO_PNG_OPTIMIZER_FLAGS="$(DEMO_PNG_OPTIMIZER_FLAGS)" \
		python3 tools/demo-screens.py --app "$(BUILD_DIR)/muzaiten-qt-fixture" --output "$(DEMO_SCREEN_DIR)" \
		--demo-size "$(DEMO_SIZE)" --demo-search "$(DEMO_SEARCH)" \
		$(if $(filter-out 0 false no,$(DEMO_SEARCH_VIDEO)),--demo-search-video) \
		--demo-search-delay-ms "$(DEMO_SEARCH_DELAY_MS)" \
		--demo-library-artist "$(DEMO_LIBRARY_ARTIST)" --demo-library-album "$(DEMO_LIBRARY_ALBUM)" \
		--demo-library-track "$(DEMO_LIBRARY_TRACK)" --demo-queue-track "$(DEMO_QUEUE_TRACK)" \
		--demo-playlist-name "$(DEMO_PLAYLIST_NAME)" --demo-playlist-track "$(DEMO_PLAYLIST_TRACK)" \
		--demo-file-explorer-library-path "$(DEMO_FILE_EXPLORER_LIBRARY_PATH)" --demo-file-explorer-library-track "$(DEMO_FILE_EXPLORER_LIBRARY_TRACK)" \
		--demo-file-explorer-system-path "$(DEMO_FILE_EXPLORER_SYSTEM_PATH)" --demo-file-explorer-system-track "$(DEMO_FILE_EXPLORER_SYSTEM_TRACK)" \
		--demo-now-playing "$(DEMO_NOW_PLAYING)" \
		--demo-now-playing-state "$(DEMO_NOW_PLAYING_STATE)" \
		--demo-now-playing-position "$(DEMO_NOW_PLAYING_POSITION)"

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

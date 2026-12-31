#!/usr/bin/env bash
# Link the configured desktop input and rendering objects into private CPU fixtures.
# Usage: tests/check_umber_access.sh [BUILD_DIR]
set -euo pipefail
tests=$(cd "$(dirname "$0")" && pwd)
cd "${1:-$tests/../build}"
cache=${XDG_CACHE_HOME:-"$HOME/.cache"}/muzaiten
mkdir -p "$cache"
scratch=$(mktemp -d "$cache/access.XXXXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
export TMPDIR="$scratch"
mkdir -m 700 "$scratch"/{home,run}
objects=CMakeFiles/muzaiten-umber.dir/src/umber
if [[ ! -e "$objects/main.c.o" ]]; then
    echo "skipped: this build tree holds no object files"
    exit 77
fi
# The desktop entry object owns the native picker handlers.
objcopy --redefine-sym main=unused_desktop_entry "$objects/main.c.o" "$scratch/entry.o"
read -ra compile <<<"$(ninja -t commands "$objects/ui_core.c.o" | tail -1)"
read -ra link <<<"$(ninja -t commands muzaiten-umber | tail -1)"
features=()
for arg in "${compile[@]}"; do
    case "$arg" in
        -DMUZAITEN_HAVE_*|-DMUZAITEN_UMBER_DEV_TOOLS=*|-I*) features+=("$arg") ;;
    esac
done
desktop=("$scratch/entry.o")
libs=()
linked=false
for arg in "${link[@]}"; do
    if "$linked"; then
        [[ "$arg" == "&&" ]] && break
        libs+=("$arg")
    elif [[ "$arg" == muzaiten-umber ]]; then
        linked=true
    elif [[ "$arg" == "$objects"/*.o && "$arg" != "$objects/main.c.o" ]]; then
        desktop+=("$arg")
    fi
done
for fixture in test_umber_access test_umber_access_actions test_umber_artwork test_umber_queue_paging \
               test_umber_catalogue_scroll test_umber_catalogue_cache test_umber_observed_drawer test_umber_savedplay \
               test_umber_panel_traversal test_umber_live_view test_umber_player_dialogs test_umber_audio_dialog \
               test_umber_pins test_umber_radio_editors test_umber_import_dialog test_umber_dialog_frame \
               test_umber_classic_editors test_umber_playlist_dialogs test_umber_scrobble_threshold_ipc \
               test_umber_runtime_polish; do
    "${CC:-cc}" -std=c11 -D_XOPEN_SOURCE=700 "${features[@]}" -Wall -Wextra -Werror \
        -o "$scratch/$fixture" "$tests/$fixture.c" "${desktop[@]}" "${libs[@]}"
    env -i HOME="$scratch/home" PATH="$PATH" LANG=C.UTF-8 TMPDIR="$scratch" \
        XDG_RUNTIME_DIR="$scratch/run" MUZAITEN_STATE_ROOT="$(mktemp -d "$scratch/profile.XXXXXXXX")" \
        MUZAITEN_DEMO_SILENT_AUDIO=1 QT_QPA_PLATFORM=offscreen SDL_VIDEO_DRIVER=offscreen \
        SDL_AUDIO_DRIVER=dummy dbus-run-session -- "$scratch/$fixture"
done

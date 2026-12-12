#!/usr/bin/env bash
# Exercise the configured desktop objects with a deterministic visible clock.
set -euo pipefail
cd "$(dirname "$0")/../build"
cache=${XDG_CACHE_HOME:-"$HOME/.cache"}/muzaiten
mkdir -p "$cache"
scratch=$(mktemp -d "$cache/marquee.XXXXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
export TMPDIR="$scratch"
mkdir -m 700 "$scratch"/{home,run}
objects=CMakeFiles/muzaiten-umber.dir/src/umber
objcopy --redefine-sym main=unused_desktop_entry "$objects/main.c.o" "$scratch/entry.o"
read -ra compile <<<"$(ninja -t commands "$objects/ui_core.c.o" | tail -1)"
read -ra link <<<"$(ninja -t commands muzaiten-umber | tail -1)"
features=()
for arg in "${compile[@]}"; do
    case "$arg" in
        -DMUZAITEN_HAVE_*|-DMUZAITEN_UMBER_DEV_TOOLS=*) features+=("$arg") ;;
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
cc -std=c11 -D_XOPEN_SOURCE=700 "${features[@]}" \
   -I../src/umber -I../src/umber/p6 -I../third_party/gishur/include -I../third_party/umber/include \
   -Igenerated/umber-include -I../third_party/umber-shell/include -Wall -Wextra -Werror \
   -Wl,--wrap=SDL_GetTicksNS,--wrap=ush_host_visible_clock_ns -o "$scratch/check" \
   ../tests/test_umber_marquee.c "${desktop[@]}" "${libs[@]}"
for backend in "${@:-cpu}"; do
    env -i HOME="$scratch/home" PATH="$PATH" LANG=C.UTF-8 TMPDIR="$scratch" \
        XDG_RUNTIME_DIR="$scratch/run" MUZAITEN_STATE_ROOT="$(mktemp -d "$scratch/profile.XXXXXXXX")" \
        MUZAITEN_DEMO_SILENT_AUDIO=1 MUZAITEN_LASTFM_API_KEY= MUZAITEN_LASTFM_SHARED_SECRET= \
        QT_QPA_PLATFORM=offscreen SDL_VIDEO_DRIVER=offscreen SDL_AUDIO_DRIVER=dummy \
        dbus-run-session -- "$scratch/check" "$backend"
done

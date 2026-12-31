#!/usr/bin/env bash
# Show whether a change to the desktop's code changes what it draws.
#
#   tests/check_umber_frames.sh OTHER_CHECKOUT   compare this checkout with another, both built
#   tests/check_umber_frames.sh                  print the digests of this one
#   FRAME=demo/classic/dark/library tests/check_umber_frames.sh
#                                                print the drawing commands of the states with that name
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
scratch=$(mktemp -d "${TMPDIR:-/tmp}/umber-frames.XXXXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
mkdir -m 700 "$scratch"/{home,run,profile}

digests() { # CHECKOUT NAME
    cd "$1/build"
    local objects=CMakeFiles/muzaiten-umber.dir/src/umber arg linked=false
    local -a compile link features=() desktop=("$scratch/$2-entry.o") libs=()
    objcopy --redefine-sym main=unused_desktop_entry "$objects/main.c.o" "$scratch/$2-entry.o"
    read -ra compile <<<"$(ninja -t commands "$objects/ui_core.c.o" | tail -1)"
    read -ra link <<<"$(ninja -t commands muzaiten-umber | tail -1)"
    for arg in "${compile[@]}"; do
        [[ $arg == -DMUZAITEN_HAVE_* || $arg == -DMUZAITEN_UMBER_DEV_TOOLS=* ]] && features+=("$arg")
    done
    for arg in "${link[@]}"; do
        if "$linked"; then
            [[ $arg == "&&" ]] && break
            libs+=("$arg")
        elif [[ $arg == muzaiten-umber ]]; then
            linked=true
        elif [[ $arg == "$objects"/*.o && $arg != "$objects/main.c.o" ]]; then
            desktop+=("$arg")
        fi
    done
    # The fixture comes from this checkout, the headers from the one that is measured.
    cc -std=c11 -D_XOPEN_SOURCE=700 "${features[@]}" -I../src/umber -I../src/umber/p6 -I../third_party/gishur/include \
       -I../third_party/umber/include -Igenerated/umber-include -I../third_party/umber-shell/include -Wall -Wextra \
       -Wl,--wrap=SDL_GetTicksNS,--wrap=SDL_GetTicks,--wrap=ush_host_visible_clock_ns,--wrap=mzt_now_ms,--wrap=SDL_OpenURL \
       -o "$scratch/$2" "$here/tests/test_umber_frames.c" "${desktop[@]}" "${libs[@]}"
    rm -rf "$scratch/profile" && mkdir -m 700 "$scratch/profile"
    # The fixture clicks everywhere. Without a PATH it can start no other program.
    env -i HOME="$scratch/home" PATH="$PATH" LANG=C.UTF-8 TMPDIR="$scratch" FRAME="${FRAME:-}" \
        XDG_RUNTIME_DIR="$scratch/run" MUZAITEN_STATE_ROOT="$scratch/profile" MUZAITEN_DEMO_SILENT_AUDIO=1 \
        SDL_VIDEO_DRIVER=offscreen SDL_AUDIO_DRIVER=dummy \
        dbus-run-session -- env PATH=/nonexistent "$scratch/$2" > "$scratch/$2.txt"
}

digests "$here" this
if [[ $# -eq 0 ]]; then
    cat "$scratch/this.txt"
    exit
fi
digests "$(cd "$1" && pwd)" other
if changed=$(diff "$scratch/other.txt" "$scratch/this.txt" | sed -n 's/^> //p') && [[ -z $changed ]]; then
    echo "PASS all $(wc -l < "$scratch/this.txt") states draw the same"
else
    printf '%s\n' "$changed" | awk '{print $1, $2}'
    echo "$(wc -l <<<"$changed") of $(wc -l < "$scratch/this.txt") states draw something else" >&2
    exit 1
fi

#!/usr/bin/env bash
# Run from the repository root. Each directory represents one complete calibration.
set -euo pipefail
umask 077
if [[ $# -lt 2 || $# -gt 4 ]]; then
    printf 'usage: %s NEW_DIRECTORY cpu|gpu [COMPUTE_TSV [SKIP_BLOCKS]]\n' "$0" >&2
    exit 2
fi
case "$2" in
    cpu) selection=(--cpu) ;;
    gpu) selection=() ;;
    *) exit 2 ;;
esac
compute=()
if [[ $# -ge 3 ]]; then
    compute=(--compute "$3" --skip-blocks "${4:-0}")
fi
mkdir -- "$1"
out=$(cd -- "$1" && pwd)
cache="${XDG_CACHE_HOME:-"$HOME/.cache"}/umber/calibration"
mkdir -p "$cache"
exec 9>"$cache/device.lock"
flock -n 9 || { echo 'Another calibration owns the device' >&2; exit 1; }
scratch=$(mktemp -d "$cache/run.XXXXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
export TMPDIR="$scratch"
make -j2 OUT="$scratch" "$scratch/libumber.a" "$scratch/umber-autopsy" >"$out/build.log" 2>&1
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Wshadow -Werror -Iinclude -Isrc -Iextensions/autopsy \
    tools/calibration/frames.c "$scratch/libumber_autopsy.a" "$scratch/libumber.a" \
    -Wl,--wrap=umber_text_place -Wl,--wrap=umber_text_reuse_frame \
    $(make --no-print-directory libs) -o "$scratch/frames"
sha256sum tools/calibration/{frames.c,run.sh,report.py} tests/fonts/LiberationMono-Regular.ttf >"$out/inputs.sha256"
git rev-parse HEAD >"$out/revision"
git status --porcelain --untracked-files=normal >"$out/changes"
export XDG_CACHE_HOME="$scratch" XDG_RUNTIME_DIR="$scratch" HOME="$scratch"
unset DISPLAY WAYLAND_DISPLAY DBUS_SESSION_BUS_ADDRESS
capture="$scratch/static.umbf"
"$scratch/frames" tests/fonts/LiberationMono-Regular.ttf "$capture" "$2" >"$out/frames.tsv" 2>"$out/device.txt"
profile=(--rounds 4 --warmup 2 --seed 7 --no-elements --no-primitives "${selection[@]}")
"$scratch/umber-autopsy" run "${profile[@]}" --json "$out/autopsy.json" "$capture" >"$out/autopsy.log" 2>&1
"$scratch/umber-autopsy" compare "${profile[@]}" --profiles vk13,vk11 --json "$out/compare.json" "$capture" >"$out/compare.log" 2>&1
python3 -IB tools/calibration/report.py "$out" "${compute[@]}" > "$out/report.json"
printf 'Calibration receipt in %s/report.json\n' "$out"

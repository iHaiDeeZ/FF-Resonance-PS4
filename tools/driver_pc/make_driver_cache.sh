#!/usr/bin/env bash
# The console's shader cache, made on the PC: every pipeline of the recipes compiled by the PS4 build of the driver
# (build.sh) and written into one read-only file the package carries and the driver looks in first.
#
#   make_driver_cache.sh <driver build> <runtime> <shader pack> <recipes> <out>
#     driver build: the Mesa build folder the package links (PS4_MESA_BUILD), e.g. ~/ffrl-mesa/build
#     runtime:      a plain Linux build of the live runtime (port/live/rt/build_gfx.sh: build/live-linux/ffrs_live_gfx)
#     out:          writes <out>.foz, <out>_idx.foz and <out>.txt (what it was made from: port/live/ps4/build.sh compares)
#   MORE="a.nxj b.nxj": recipes the console does not make at its start, for <out>-more.foz and its index, which it reads
#     when one is asked for (predicted ones: tools/nx2jaguar_pipelines.py). No spaces in the names.
#   GUESS="--vs 10 --states 3": guess_pipelines.py's as well (17 MB and two minutes of 4 cores for these numbers)
#
# Run it again whenever the driver, the shader pack, the recipes or how vk_backend.c makes pipelines changes. An old file
# is never wrong, only missing entries (an entry's name covers all that was asked for), except after a change of the
# driver's compiler: its build id is kept, so build.sh refuses a file made by other driver code.
set -euo pipefail
[ $# = 5 ] || { sed -n 2,20p "$0"; exit 2; }
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DRIVER="$(realpath "$1")"; RUNTIME="$(realpath "$2")"; PACK="$(realpath "$3")"; RECIPES="$(realpath "$4")"; OUT="$(realpath -m "$5")"
W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
bash "$HERE/build.sh" "$DRIVER" "$W/ps4radv.so" > "$W/link.txt" 2>&1 || { cat "$W/link.txt"; exit 1; }
SUM="$(bash "$HERE/build.sh" "$DRIVER" sum)"
PACK_SUM="$(sha256sum < "$PACK")"; RECIPES_SUM="$(sha256sum < "$RECIPES")"
run() {   # <log> VAR=value...
    local log="$1"; shift
    env FF_NVN=vulkan FF_GFX_PLACED=0 FF_PIPELINE_COMPILE=1 FF_VK_LIB="$W/ps4radv.so" FF_XLATE_SUBGROUP=64 FF_SHADER_PACK="$PACK" \
        FF_PIPELINE_WARM="$RECIPES" FF_PIPELINE_HISTORY=0 FF_PIPELINE_MISSED=0 FF_PIPELINE_THREADS="${JOBS:-4}" FF_LOG="$log" "$@" \
        "$RUNTIME" --save "$W/save" > "$log.out" 2>&1 || { tail -20 "$log" "$log.out"; return 1; }
    grep -o "compile: .*" "$log" | grep -v "^compile: [gc][ro][am]p" || true
}
mkdir -p "$W/a" "$W/b" "$W/save" "$(dirname "$OUT")"
rm -f "$OUT.txt" "$OUT-more.foz" "$OUT-more_idx.foz"
run "$W/make.log" MESA_SHADER_CACHE_DIR="$W/a"
# (a recipe whose shader the pack lacks is passed over by the runtime without a word)
HAVE="$(sed -nE 's/.*prewarmed ([0-9]+) graphics and ([0-9]+) compute .*; ([0-9]+) more compute.*/\1 \2 \3/p' "$W/make.log" | awk '{n += $1 + $2 + $3} END {print n + 0}')"
WANT=$(($(stat -c %s "$RECIPES") / 1136))
[ "$HAVE" = "$WANT" ] || { echo "$HAVE of $WANT recipes made: the pack lacks shaders of the others" >&2; exit 1; }
python3 -B "$HERE/driver_cache.py" pack "$W/a" "$OUT"
# Again, reading the file made: everything must come from it, and nothing be left to write
run "$W/check.log" MESA_SHADER_CACHE_DIR="$W/b" MESA_DISK_CACHE_COMBINE_RW_WITH_RO_FOZ=1 MESA_DISK_CACHE_READ_ONLY_FOZ_DBS="$OUT"
nothing_left() {
    local n; n="$(find "$W/b" -type f ! -name index ! -name marker | wc -l)"
    [ "$n" = 0 ] || { echo "$n entries were compiled again with the file in use" >&2; exit 1; }
}
nothing_left
: > "$W/more.nxj"
# shellcheck disable=SC2086
[ -z "${MORE:-}" ] || cat $MORE > "$W/more.nxj"
# shellcheck disable=SC2086
[ -z "${GUESS:-}" ] || { python3 -B "$HERE/guess_pipelines.py" "$PACK" "$RECIPES" "$W/guess.nxj" $GUESS; cat "$W/guess.nxj" >> "$W/more.nxj"; }
if [ -s "$W/more.nxj" ]; then
    run "$W/more.log" MESA_SHADER_CACHE_DIR="$W/a" FF_PIPELINE_WARM="$W/more.nxj"
    python3 -B "$HERE/driver_cache.py" pack "$W/a" "$OUT-more" "$OUT.foz"
    run "$W/check-more.log" MESA_SHADER_CACHE_DIR="$W/b" FF_PIPELINE_WARM="$W/more.nxj" MESA_DISK_CACHE_COMBINE_RW_WITH_RO_FOZ=1 \
        MESA_DISK_CACHE_READ_ONLY_FOZ_DBS="$OUT,$OUT-more"
    nothing_left
fi
MADE=("$OUT.foz" "${OUT}_idx.foz"); [ ! -f "$OUT-more.foz" ] || MADE+=("$OUT-more.foz" "$OUT-more_idx.foz")
FILES="$(cat "${MADE[@]}" | sha256sum)"
{ echo "driver $SUM"; echo "shaders ${PACK_SUM%% *}"; echo "recipes ${RECIPES_SUM%% *}"; echo "files ${FILES%% *}"; } > "$OUT.txt"
ls -la "$OUT"*

#!/usr/bin/env bash
# The Linux live runtime linked with the objects of the host game library (build/full/host/obj, tools/full_build.sh
# host) instead of build/live-linux/obj: the same lifted code, flags, prelude, HLE sites and per-site dispatch as the
# PS4's game_full.so (-march=btver2 -O1 release, -mno-sse4a), so a Linux run measures what the console runs.
# port/live/rt/build_rt.sh and build_gfx.sh do the work (FF_OUT, FF_LIFTED_OBJ), into build/live-linux-hle, so the
# objects of the other builds stay as they are.
#   bash tools/hle/link_linux.sh            -> build/live-linux-hle/ffrs_live (no graphics) and ffrs_live_gfx
# Run them like build/live-linux's (FF_NVN=vulkan, FF_INPUT_SCRIPT=...). The settings hle_native, hle_plt and
# hle_dispatch (or FF_HLE_NATIVE / FF_HLE_PLT / FF_HLE_DISPATCH = off) switch the three parts off for A/B runs.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT="$ROOT/build/live-linux-hle"
LIB="$ROOT/build/full/host"
[[ -f "$LIB/obj/hle_native.o" ]] || { echo "no HLE objects in $LIB: run FULL_HLE=1 bash tools/full_build.sh host" >&2; exit 2; }
mkdir -p "$OUT/rt" "$OUT/gfx" "$OUT/libobj"
# the library's objects, linked into the executable (build_rt.sh and build_gfx.sh link every *.o of FF_LIFTED_OBJ)
find "$OUT/libobj" -name '*.o' -delete
while read -r o; do ln -sf "$ROOT/$o" "$OUT/libobj/$(basename "$o")"; done < "$LIB/objects.rsp"
ln -sf "$LIB/obj/ff_fma.o" "$OUT/libobj/ff_fma.o"
export FF_OUT="$OUT" FF_LIFTED_OBJ="$OUT/libobj" FFMPEG="${FFMPEG:-$ROOT/build/live-linux/ffmpeg-vp9}"
bash "$ROOT/port/live/rt/build_rt.sh"
bash "$ROOT/port/live/rt/build_gfx.sh"
ls -la "$OUT/ffrs_live" "$OUT/ffrs_live_gfx"

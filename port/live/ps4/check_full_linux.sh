#!/usr/bin/env bash
# The PS4 eboot's way of running the game, checked on Linux: the live runtime built with FF_FULL_LIBRARY (as
# port/live/ps4/build.sh builds it, but with platform_linux.c) loads build/full/host/game_full.so through
# port/live/elf_loader.c at the fixed address the PS4 uses (port/live/ps4/full_library.c) instead of linking the
# lifted objects. Linked without PIE so the runtime's code sits at 0x400000 as the eboot's does, which puts the
# library within the dispatch table's 4 GiB reach.
#   bash port/live/ps4/check_full_linux.sh [seconds]   -> build/live-linux/ffrs_live_full, then two runs:
#   1. FF_IPC_SELFTEST (must print "PASS: 282 checks"); 2. the game to nvnBootstrapLoader (FF_NVN unset: stops there).
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
RT="$ROOT/port/live/rt"
PS4="$ROOT/port/live/ps4"
OUT="$ROOT/build/live-linux"
OBJ="$OUT/full-rt"
CC="${CC:-clang-21}"
SECONDS_RUN="${1:-90}"
mkdir -p "$OBJ"
FLAGS=(-O2 -g -std=gnu11 -march=x86-64-v2 -fno-strict-aliasing -Wall -Wno-unused-function -Wno-unused-parameter
       -fno-pie -DFF_FULL_LIBRARY=1 -I "$RT" -I "$ROOT/port/live" -I "$ROOT/build/lifted")
srcs=()
for s in "$RT"/*.c; do [[ "$s" == *_ps4.c ]] || srcs+=("$s"); done
srcs+=("$RT"/diag/*.c)   # (diagnostics: kernel.c, svc.c, services_hid.c and main.c call them)
srcs+=("$PS4/full_library.c" "$PS4/direct_shim_linux.c" "$ROOT/port/live/elf_loader.c")
objs=()
for s in "${srcs[@]}"; do
    o="$OBJ/$(basename "$s" .c).o"
    objs+=("$o")
    "$CC" "${FLAGS[@]}" -c "$s" -o "$o" &
done
wait
"$CC" -fuse-ld=lld -no-pie -o "$OUT/ffrs_live_full" "${objs[@]}" -lm -lpthread -Wl,--no-undefined
ls -la "$OUT/ffrs_live_full"
cd "$ROOT"
echo "== IPC selftest"
FF_IPC_SELFTEST=build/live-linux/ipc_ref/conformance.bin "$OUT/ffrs_live_full" > "$OUT/full-selftest.log" 2>&1 || true
grep -E "PASS|FAIL|FATAL" "$OUT/full-selftest.log" | tail -3
echo "== boot to nvnBootstrapLoader (at most $SECONDS_RUN s)"
"$OUT/ffrs_live_full" --seconds "$SECONDS_RUN" > "$OUT/full-boot.log" 2>&1 || true
grep -E "full:|dispatch:|ENTER nnMain|nvnBootstrapLoader|FATAL|stats:" "$OUT/full-boot.log" | tail -12

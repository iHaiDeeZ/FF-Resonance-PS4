#!/usr/bin/env bash
# The PS4 platform layer (port/live/rt/platform_ps4.c) running the real game on Linux: the runtime built as the eboot
# is (FF_FULL_LIBRARY: game_full.so through elf_loader.c at the PS4's address), with platform_ps4.c in place of
# platform_linux.c and libkernel replaced by port/live/ps4/ps4_shim_linux.c (direct memory from a memfd, 16 KiB
# granularity enforced, FreeBSD signal frames). Exercises lazy direct memory (bookings, 4 KiB quarters of 16 KiB pages,
# the fault path, decommit and re-reserve), guest memory handed to a placed map and back (FF_PS4_REBIND_SELFTEST),
# scePthread objects, the log and env files. Not covered: the ps4-kit runtime (heap, lazy thread stacks, crash.log)
# and the console's own kernel.
#   bash port/live/ps4/check_platform_linux.sh [seconds]   -> build/live-linux/ffrs_live_ps4check
#   logs: build/live-linux/ps4check/{rebind,selftest,boot,park}.log
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
RT="$ROOT/port/live/rt"
PS4="$ROOT/port/live/ps4"
OUT="$ROOT/build/live-linux"
DATA="$OUT/ps4check"
OBJ="$OUT/ps4check-obj"
CC="${CC:-clang-21}"
SECONDS_RUN="${1:-60}"
mkdir -p "$OBJ" "$DATA/app0"
FLAGS=(-O2 -g -std=gnu11 -march=x86-64-v2 -fno-strict-aliasing -Wall -Wno-unused-function -Wno-unused-parameter
       -fno-pie -DFF_FULL_LIBRARY=1 -DFF_PS4_HOST_CHECK=1 "-DFFRL_DATA=\"$DATA\"" "-DFFRL_APP0=\"$DATA/app0\""
       -I "$RT" -I "$ROOT/port/live" -I "$ROOT/build/lifted")
srcs=("$RT/platform_ps4.c")
for s in "$RT"/*.c; do [[ "$s" == *_ps4.c || "$s" == */platform_linux.c ]] || srcs+=("$s"); done
srcs+=("$RT"/diag/*.c)   # (diagnostics: kernel.c, svc.c, services_hid.c and main.c call them)
srcs+=("$PS4/full_library.c" "$PS4/ps4_shim_linux.c" "$ROOT/port/live/elf_loader.c")
objs=()
for s in "${srcs[@]}"; do
    o="$OBJ/$(basename "$s" .c).o"
    objs+=("$o")
    "$CC" "${FLAGS[@]}" -c "$s" -o "$o" &
done
wait
"$CC" -fuse-ld=lld -no-pie -o "$OUT/ffrs_live_ps4check" "${objs[@]}" -lm -lpthread -Wl,--no-undefined
cd "$ROOT"
run() {   # run <name> <env...> -- <args...>
    local name="$1"; shift
    local envs=()
    while [ "$1" != -- ]; do envs+=("$1"); shift; done
    shift
    rm -f "$DATA/live.log"
    env "${envs[@]}" "$OUT/ffrs_live_ps4check" "$@" > "$DATA/$name.out" 2>&1 || true
    cp "$DATA/live.log" "$DATA/$name.log" 2>/dev/null || true
}
echo "== placed-map hand-over (plat_guest_rebind / plat_guest_unbind)"
run rebind FF_PS4_REBIND_SELFTEST=1 --
cat "$DATA/rebind.log" "$DATA/rebind.out" 2>/dev/null | grep -E "rebind selftest|FATAL" | tail -3 || echo "rebind selftest: no result (see $DATA/rebind.out)"
echo "== lazy backing under concurrent first touches (FF_PS4_BACKING_SELFTEST; the 01.06 console crash)"
run backing FF_PS4_BACKING_SELFTEST=1 --
grep -E "backing selftest" "$DATA/backing.log" "$DATA/backing.out" | tail -1
echo "== IPC selftest"
run selftest FF_IPC_SELFTEST=build/live-linux/ipc_ref/conformance.bin --
grep -E "PASS|FAIL|FATAL" "$DATA/selftest.log" | tail -3
echo "== boot to nvnBootstrapLoader"
run boot X=1 -- --seconds "$SECONDS_RUN"
grep -E "\[ps4\]|full:|ENTER nnMain|nvnBootstrapLoader|FATAL|stats: graphics" "$DATA/boot.log" | tail -14
echo "== FF_NVN=park for $SECONDS_RUN s"
run park FF_NVN=park -- --seconds "$SECONDS_RUN"
grep -E "FATAL|stats:|\[ps4\] exit" "$DATA/park.log" | tail -4
echo "== fault addresses decoded from the instruction (rt/x86_fault_addr.h, for shadPS4 on Windows: si_addr = rip)"
"$CC" -O2 -march=btver2 -I "$RT" "$ROOT/tools/test_x86_fault_addr.c" -o "$OBJ/test_x86_fault_addr" && "$OBJ/test_x86_fault_addr" | tail -2
echo "== FF_NVN=park for $SECONDS_RUN s, faults reported as shadPS4 does (FF_SHIM_PC_AS_ADDR=1)"
run parkpc FF_NVN=park FF_SHIM_PC_AS_ADDR=1 -- --seconds "$SECONDS_RUN"
grep -E "FATAL|stats:|\[ps4\] exit|instruction's address" "$DATA/parkpc.log" "$DATA/parkpc.out" | tail -5

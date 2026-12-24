#!/usr/bin/env bash
# Correctness and speed of port/live/full/ff_fma.c against the host's FMA instruction (test_fma.c). Needs a host with
# FMA3. The code under test is compiled like game_full.so's host build: -march=btver2 -mno-sse4a, so no FMA.
#   bash port/live/full/check_fma.sh [millions per generator per mode, default 1]
set -euo pipefail
cd "$(dirname "$0")/../../.."
out=build/full/fma
sdk=${OPENORBIS:-/opt/pacbrew/ps4/openorbis}
mkdir -p "$out"
grep -qw fma /proc/cpuinfo || { echo "check_fma.sh: this host has no FMA instruction to compare with" >&2; exit 2; }
clang-21 -O2 -mfma -c port/live/full/test_fma_ref.c -o "$out/test_fma_ref.o"
# OpenOrbis's libc fma, the one the eboot links today, under another name (optional: only for the speed table).
extra=()
if [[ -f "$sdk/lib/libc.a" ]]; then
    (cd "$out" && ar x "$sdk/lib/libc.a" fma.lo && llvm-objcopy-21 --redefine-sym fma=oo_fma fma.lo oo_fma.o && rm fma.lo)
    extra+=("$out/oo_fma.o")
fi
clang-21 -target x86_64-pc-linux-gnu -march=btver2 -mno-sse4a -O2 -Wall port/live/full/test_fma.c \
    "$out/test_fma_ref.o" "${extra[@]}" -lm -o "$out/test_fma"
"$out/test_fma" "${1:-1}"
echo "with glibc's generic fma (GLIBC_TUNABLES=glibc.cpu.hwcaps=-FMA,-AVX2):"
GLIBC_TUNABLES=glibc.cpu.hwcaps=-FMA,-AVX2 "$out/test_fma" 0 | grep 'libm'

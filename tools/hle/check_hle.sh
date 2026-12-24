#!/usr/bin/env bash
# Differential test of the native routines (port/live/full/hle/hle_native.c) against the game's own lifted routines:
# links port/live/full/hle/test_hle.c with every object of the host library (build/full/host, FULL_HLE=1) and runs it
# on the relocated module images. Every native site of the library's table gets [cases] random cases (default 20000):
# x0 and every byte of a 256 KiB area that ends at an inaccessible page must match, with the lift's indirect branches
# through rt_dispatch and through the per-site lookup, and again with every site on (the prelude's FN_ENTER paths).
# Then it times the lifts, the guest functions with their sites on, and the native routines.
#   bash tools/hle/check_hle.sh [cases] [seed]
set -euo pipefail
cd "$(dirname "$0")/../.."
out=build/full/host
t=build/full/hle-test
[[ -f $out/obj/hle_native.o && -f $out/obj/hle_table.o && -f $out/objects.rsp ]] ||
    { echo "no host library with HLE sites: run FULL_HLE=1 bash tools/full_build.sh host" >&2; exit 2; }
mkdir -p "$t"
clang-21 -O2 -g -march=btver2 -mno-sse4a -fno-strict-aliasing -Ireferences/totk/runtime -Ibuild/lifted \
    -Iport/live/full/hle -Iport/live/rt -c port/live/full/hle/test_hle.c -o "$t/test_hle.o"
clang-21 -fuse-ld=lld -no-pie -o "$t/test_hle" "$t/test_hle.o" "$out/obj/ff_fma.o" @"$out/objects.rsp" -lm
"$t/test_hle" build/resume-bulk "${1:-20000}" "${2:-1}"

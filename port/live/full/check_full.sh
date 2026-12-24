#!/usr/bin/env bash
# Linux load check of the full libraries (tools/full_build.sh): loads build/full/<target>/game_full.so through
# port/live/elf_loader.c with port/live/host_direct_shim.c and trap stubs for every import. Runs no guest code.
#   bash port/live/full/check_full.sh [host|ps4 ...]   (default: host ps4)
set -euo pipefail
cd "$(dirname "$0")/../../.."
out=build/full
mkdir -p "$out"
clang-21 -O2 -Wall -Iport/live port/live/full/test_full_load.c port/live/elf_loader.c -o "$out/test_full_load"
counts=$(python3 -c '
import json
print(" ".join(str(json.load(open(f"build/lifted/{m}/manifest.json"))["function_count"]) for m in ("main", "subsdk0", "sdk")))')
targets=("$@")
[[ ${#targets[@]} -gt 0 ]] || targets=(host ps4)
for t in "${targets[@]}"; do
    echo "== $t"
    # shellcheck disable=SC2086
    "$out/test_full_load" "$out/$t/game_full.so" $counts
done
# The host library must be free of SSE4a (insertq/extrq/movntss/movntsd), which Intel hosts lack.
if [[ -f "$out/host/game_full.so" ]]; then
    n=$(llvm-objdump-21 -d --no-show-raw-insn "$out/host/game_full.so" | grep -cE '\b(insertq|extrq|movnts[sd])\b' || true)
    echo "host SSE4a instructions: $n"
    [[ $n == 0 ]]
fi

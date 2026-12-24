#!/usr/bin/env bash
# FFZ1 (port/live/rt/ffz.c, tools/ffz_pack.py) checked on Linux: packs FILE (default: the three module images and
# build/full/host/game_full.so) into build/live-linux/ffz/, then test_ffz_linux.c (ASan/UBSan) compares the reader's
# output with the raw file - whole and random ranges, with and without decoder threads - and decodes junk blocks.
#   bash port/live/ps4/check_ffz_linux.sh [FILE...]
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
RT="$ROOT/port/live/rt"
OUT="$ROOT/build/live-linux/ffz"
CC="${CC:-clang-21}"
mkdir -p "$OUT"
"$CC" -O2 -g -std=gnu11 -fsanitize=address,undefined -fno-sanitize-recover=undefined -I "$RT" \
    "$ROOT/port/live/ps4/test_ffz_linux.c" "$RT/ffz.c" "$RT/platform_linux.c" -o "$OUT/test_ffz" -lpthread -lm
files=("$@")
[ ${#files[@]} -gt 0 ] || files=("$ROOT/build/resume-bulk/main" "$ROOT/build/resume-bulk/subsdk0" \
                                 "$ROOT/build/resume-bulk/sdk" "$ROOT/build/full/host/game_full.so")
fail=0
for f in "${files[@]}"; do
    z="$OUT/$(basename "$f").ffz"
    [ "$z" -nt "$f" ] || python3 "$ROOT/tools/ffz_pack.py" "$f" "$z"
    echo "== $(basename "$f")"
    "$OUT/test_ffz" "$z" "$f" 100 || fail=1
done
[ $fail = 0 ] && echo "FFZ check: PASS" || { echo "FFZ check: FAIL"; exit 1; }

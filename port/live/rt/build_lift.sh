#!/usr/bin/env bash
# Compiles the whole lift (build/lifted/{main,subsdk0,sdk}: chunks and *_table.c) for the Linux live runtime into
# build/live-linux/obj/<module>/, with the flags TotK uses for generated code (tools/build_game.py GEN_FLAGS).
# Objects newer than their source are kept. Usage: build_lift.sh [jobs] [march]
set -u
P="$(cd "$(dirname "$0")/../../.." && pwd)"
JOBS=${1:-10}
MARCH=${2:--march=x86-64-v2}
O="$P/build/live-linux/obj"
export P O MARCH
for m in main subsdk0 sdk; do mkdir -p "$O/$m"; done
one() {
    src="$1"
    m=$(basename "$(dirname "$src")")
    obj="$O/$m/$(basename "${src%.c}").o"
    [ "$obj" -nt "$src" ] && exit 0
    if clang-21 -O1 -fno-strict-aliasing -Wno-return-type -Wno-unused-label -fvisibility=hidden $MARCH \
        -I"$P/port/live/rt" -I"$P/build/lifted" -c "$src" -o "$obj.tmp" 2> "$obj.err"; then
        mv "$obj.tmp" "$obj"; rm -f "$obj.err"; echo "ok $m/$(basename "$src")"
    else
        echo "FAIL $m/$(basename "$src")"; rm -f "$obj.tmp"
    fi
}
export -f one
# Tables first (largest single files), then chunks.
{ ls "$P"/build/lifted/*/*_table.c; ls "$P"/build/lifted/{main,subsdk0,sdk}/*_[0-9]*.c; } |
    xargs -d '\n' -P "$JOBS" -n 1 bash -c 'one "$0"'
echo "done: $(ls "$O"/*/*.o | wc -l) objects, $(ls "$O"/*/*.err 2>/dev/null | wc -l) failures"

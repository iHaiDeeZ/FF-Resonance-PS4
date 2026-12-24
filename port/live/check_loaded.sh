#!/usr/bin/env bash
# Linux check of the live-runtime code layout: the translated blocks of a prepared
# translation (default build/resume-bulk) are linked as game.so and loaded through
# port/live/elf_loader.c, as on the PS4. The transcript must match the static build's.
set -euo pipefail
src=${1:-build/resume-bulk}
work=${2:-build/loaded-check}
mkdir -p "$work"
for f in main subsdk0 sdk rom.bin entry.inc init_layout.h parts.list; do cp -u "$src/$f" "$work/"; done
while read -r part; do cp -u "$src/$part" "$work/"; done < "$work/parts.list"
# -mno-sse4a: btver2 (Jaguar) has SSE4a, and -O2 vectorizes with insertq/extrq, which
# Intel hosts lack. The PS4 build keeps plain -march=btver2.
flags=(-march=btver2 -mno-sse4a -fPIC -Ireferences/totk/runtime)
python3 port/compile_parts.py "$work" "${flags[@]}" -fvisibility=hidden
clang-21 -O2 "${flags[@]}" -fvisibility=hidden -I"$work" -c port/live/game_entry.c -o "$work/game_entry.o"
parts=()
while read -r part; do parts+=("$work/${part%.c}.o"); done < "$work/parts.list"
ld.lld-21 -shared -z separate-code -z max-page-size=0x4000 -z now --hash-style=sysv \
    -o "$work/game.so" "$work/game_entry.o" "${parts[@]}"
python3 port/live/gen_exports.py "$work/game.so" "$work/exports.c"
clang-21 -O2 -march=btver2 -mno-sse4a -DFF_LOADED_CODE -DIMAGE_DIR=\"$work/\" -Ireferences/totk/runtime -Iport/live -I"$work" \
    port/init_probe.c port/check_init.c "$work/exports.c" port/live/elf_loader.c port/live/host_direct_shim.c \
    -lm -rdynamic -o "$work/check_loaded"
"$work/check_loaded" "PASS: UE 1080p startup"

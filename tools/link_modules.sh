#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
exefs=${1:-input/extracted/0100606026F12000/exefs}
export JAGUAR_OPT=Oz
for module in subsdk0 sdk; do bash tools/build_main.sh "$exefs" "$module"; done
obj=build/jaguar-Oz
ld.lld-21 -r "$obj/main.o" "$obj/subsdk0.o" "$obj/sdk.o" -o "$obj/combined.o.tmp"
mv "$obj/combined.o.tmp" "$obj/combined.o"
python3 tools/measure_dispatch.py "$obj/combined.o" --table build/lifted/{main/main,subsdk0/subsdk0,sdk/sdk}_table.c

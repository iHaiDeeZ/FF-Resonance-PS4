#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
exefs=${1:-input/extracted/0100606026F12000/exefs}
module=${2:-main}
case "$module" in main|subsdk0|sdk) ;; *) echo "Unknown module: $module" >&2; exit 2 ;; esac
ref=references/totk
sdk=${OPENORBIS:-/opt/pacbrew/ps4/openorbis}
out=build/lifted
opt=${JAGUAR_OPT:-O0}
case "$opt" in
    O0) obj=build/jaguar ;;
    Oz) obj=build/jaguar-Oz ;;
    *) echo "Use JAGUAR_OPT=O0 or Oz" >&2; exit 2 ;;
esac
mkdir -p "$obj"
python3 "$ref/recomp/gen.py" --exefs "$exefs" --out "$out" --modules "$module" --jobs "${LIFT_JOBS:-2}" --no-callee-saved-trust
export ref sdk obj out opt
compile_chunk() {
    local src=$1 dest
    dest="$obj/$(basename "${src%.c}").o"
    if [[ "$dest" -nt "$src" && "$dest" -nt tools/build_main.sh && "$dest" -nt "$ref/runtime" ]] && ! find "$ref/runtime" -name "*.h" -newer "$dest" -print -quit | grep -q .; then return; fi
    clang-21 -target x86_64-unknown-freebsd12 -march=btver2 -ffreestanding -fPIC "-$opt" -isystem "$sdk/include" -I"$ref/runtime" -I"$out" -c "$src" -o "$dest.$BASHPID.tmp" && mv "$dest.$BASHPID.tmp" "$dest"
}
export -f compile_chunk
python3 - "$out/$module" <<'PY' > "$obj/$module.sources.txt"
import json, sys
from pathlib import Path
root = Path(sys.argv[1])
manifest = json.loads((root / "manifest.json").read_text())
for filename in [*manifest["chunks"], manifest["table"]]:
    print(root / filename)
PY
xargs -P "${COMPILE_JOBS:-8}" -n 1 bash -c 'compile_chunk "$1"' _ < "$obj/$module.sources.txt"
sed -E "s@.*/([^/]+)\.c\$@$obj/\1.o@" "$obj/$module.sources.txt" > "$obj/$module.objects.rsp"
ld.lld-21 -r @"$obj/$module.objects.rsp" -o "$obj/$module.o.tmp"
mv "$obj/$module.o.tmp" "$obj/$module.o"

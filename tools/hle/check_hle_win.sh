#!/usr/bin/env bash
# The differential test of tools/hle/check_hle.sh on Windows (Git Bash), for when no Linux is at hand: the same
# test (port/live/full/hle/test_hle.c) and the same lifted code, compiled by clang for x86_64-w64-windows-gnu with the
# library's flags (-march=btver2 -O1, the prelude, each unit's HLE header) and linked by MinGW gcc. Only the units
# that can run during the test are compiled: the sdk and subsdk0 modules (libc, and the targets of every thunk) and
# the main units that hold a native site. A function of any other unit is a stub that stops the test.
#   bash tools/hle/check_hle_win.sh [cases] [seed]
# CLANG (default: clang on PATH; LLVM 18 was used here) and GCC (MinGW gcc on PATH) choose the compilers.
# The scan goes to build/full/hle-win/hle, the objects to build/full/hle-win/obj.
set -euo pipefail
cd "$(dirname "$0")/../.."
CLANG=${CLANG:-$(command -v clang || true)}
[[ -n "$CLANG" ]] || { echo "set CLANG to clang.exe" >&2; exit 2; }
NM=${NM:-$(dirname "$CLANG")/llvm-nm.exe}
GCC=${GCC:-gcc}
PY=${PY:-python}
T=build/full/hle-win
jobs=${JOBS:-12}
mkdir -p "$T/obj" "$T/log"
"$PY" -I tools/hle/hle_scan.py --lift build/lifted --images build/resume-bulk --out "$T/hle" > "$T/log/scan.log"
tail -3 "$T/log/scan.log"
flags=(--target=x86_64-w64-windows-gnu -march=btver2 -O1 -fno-strict-aliasing -DFF_FULL_NO_FNPROF -fomit-frame-pointer
       -Wno-return-type -Wno-unused-label -Ireferences/totk/runtime -Ibuild/lifted -Iport/live/full/hle -Iport/live/rt)
units=$("$PY" -I -c '
import json, sys
s = json.load(open(sys.argv[1]))["sites"]
print(" ".join(sorted({x["unit"] for x in s if x["type"] == "native" and x["unit"].startswith("main_")})))' "$T/hle/sites.json")
for f in build/lifted/sdk/sdk_[0-9]*.c build/lifted/subsdk0/subsdk0_[0-9]*.c; do units+=" $(basename "$f" .c)"; done
compile_unit() {
    local u=$1 mod=${1%_*} obj=$T/obj/$1.o
    [[ -f "$obj" && "$obj" -nt build/lifted/$mod/$u.c && "$obj" -nt "$T/hle/$u.h" &&
       "$obj" -nt port/live/full/full_prelude.h ]] && return 0
    "$CLANG" "${flags[@]}" -include port/live/full/full_prelude.h "-DFF_HLE_UNIT_H=\"$u.h\"" -I"$T/hle" \
        -c "build/lifted/$mod/$u.c" -o "$obj" 2> "$T/log/$u.log" || { echo "compile $u failed" >&2; return 1; }
}
export -f compile_unit
export CLANG T
export flags_s="${flags[*]}"
n=0; pids=()
for u in $units; do
    compile_unit "$u" & pids+=($!)
    if (( ++n % jobs == 0 )); then for p in "${pids[@]}"; do wait "$p"; done; pids=(); fi
done
for p in "${pids[@]}"; do wait "$p"; done
"$CLANG" "${flags[@]}" -O2 -c port/live/full/ff_fma.c -o "$T/obj/ff_fma.o"
"$CLANG" "${flags[@]}" -O2 -fno-builtin -c port/live/full/hle/hle_native.c -o "$T/obj/hle_native.o"
"$CLANG" "${flags[@]}" -c "$T/hle/table.c" -o "$T/obj/hle_table.o"
"$CLANG" "${flags[@]}" -O2 -DFF_HLE_TEST_TABLE -c port/live/full/hle/test_hle.c -o "$T/obj/test_hle.o"
objs=("$T"/obj/*.o)
# the functions defined (sorted, for rt_dispatch) and the ones referenced but not linked (stubs)
"$NM" --defined-only "${objs[@]}" 2>/dev/null | awk '$2 == "T" && $3 ~ /^f_[0-9a-f]+$/ {print $3}' | sort -u > "$T/defined.txt"
"$NM" -u "${objs[@]}" 2>/dev/null | awk '$2 ~ /^f_[0-9a-f]+$/ {print $2}' | sort -u | comm -23 - "$T/defined.txt" \
    > "$T/missing.txt"
"$PY" -I - "$T" <<'EOF'
import sys
t = sys.argv[1]
defined = sorted(open(f'{t}/defined.txt').read().split(), key=lambda s: int(s[2:], 16))
missing = open(f'{t}/missing.txt').read().split()
o = ['#include <stdint.h>', 'typedef struct Cpu Cpu;', 'typedef void (*GuestFn)(Cpu *);',
     'void ff_test_missing(uint64_t addr);']
o += [f'void {f}(Cpu *c);' for f in defined]
o += [f'void {f}(Cpu *c) {{ (void)c; ff_test_missing(0x{f[2:]}ull); }}' for f in missing]
o.append(f'const uint64_t ff_test_fn_count = {len(defined)};')
o.append('const uint64_t ff_test_fn_addrs[] = {' + ','.join(f'0x{f[2:]}ull' for f in defined) + '};')
o.append('const GuestFn ff_test_fn_ptrs[] = {' + ','.join(defined) + '};')
open(f'{t}/fns.c', 'w').write('\n'.join(o) + '\n')
print(f'{len(defined)} lifted functions linked, {len(missing)} stubs')
EOF
"$CLANG" "${flags[@]}" -c "$T/fns.c" -o "$T/fns.o"
"$GCC" -o "$T/test_hle.exe" "${objs[@]}" "$T/fns.o" -lm
"$T/test_hle.exe" build/resume-bulk "${1:-20000}" "${2:-1}"

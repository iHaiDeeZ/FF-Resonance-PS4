#!/usr/bin/env bash
# Compile the whole lift (build/lifted: main, subsdk0, sdk and their function tables) and link it into
# one x86-64 shared object for port/live/elf_loader.c: build/full/<target>/game_full.so.
#
#   bash tools/full_build.sh ps4    # PS4 build: -march=btver2 (Jaguar), FreeBSD target, OpenOrbis headers
#   bash tools/full_build.sh host   # Linux build of the same code with -mno-sse4a (Intel hosts lack insertq/extrq)
#
# One library, not one per module: TotK's dispatch table (runtime/dispatch.c) stores host functions as 32-bit offsets
# from one anchor, so all lifted code must sit within 4 GiB. One ET_DYN in one direct-memory allocation guarantees it.
# FULL_JOBS (default 12) compiles at once; a big chunk peaks near 400 MiB. FULL_OPT picks the level (default O1, TotK's).
# FULL_CONFIG picks the configuration (port/live/full/README.md):
#   release (default)  no FN_ENTER profiling hook (-DFF_FULL_NO_FNPROF), no frame pointers, no unwind tables
#   profile            keeps all three: the g_fnprof/fnprof_hit hook in every function, rbp chains, .eh_frame
# Both compile every lifted unit with -include port/live/full/full_prelude.h, which sends double fma to the library's
# own ff_fma/ff_fma2 (port/live/full/ff_fma.c) instead of an imported libm fma, and with -fno-plt, so the runtime's
# imports (rt_dispatch, ...) are called through the GOT rather than through PLT stubs.
# FULL_HLE=1 (default) runs tools/hle/hle_scan.py first: guest functions whose code matches a signature of
# tools/hle/hle_db.json run natively (port/live/full/hle/hle_native.c), and PLT stubs call their targets directly
# (port/live/rt/hle_abi.h). It writes one header per unit into build/full/hle; a unit is compiled with its own
# header (-DFF_HLE_UNIT_H), so a change of the sites recompiles only the units whose header changed. FULL_HLE=0 builds
# the library without sites (every FN_ENTER empty, as before).
# Objects are reused while newer than their source, the runtime headers, the prelude, their HLE header and the flags.
set -euo pipefail
cd "$(dirname "$0")/.."
target=${1:-ps4}
jobs=${FULL_JOBS:-12}
opt=${FULL_OPT:-O1}
config=${FULL_CONFIG:-release}
sdk=${OPENORBIS:-/opt/pacbrew/ps4/openorbis}
lift=build/lifted
out=build/full/$target
case "$config" in
    release) cfg=(-DFF_FULL_NO_FNPROF -fomit-frame-pointer -fno-asynchronous-unwind-tables -fno-unwind-tables) ;;
    profile) cfg=() ;;
    *) echo "FULL_CONFIG must be release or profile" >&2; exit 2 ;;
esac
common=(-march=btver2 "-$opt" -fno-strict-aliasing -fPIC -fno-plt -ffunction-sections "${cfg[@]}" -Wno-return-type
        -Wno-unused-label -Ireferences/totk/runtime -I"$lift" -Iport/live/full/hle)
case "$target" in
    ps4)  flags=(-target x86_64-pc-freebsd12-elf --sysroot="$sdk" -isystem "$sdk/include" "${common[@]}") ;;
    host) flags=(-target x86_64-pc-linux-gnu "${common[@]}" -mno-sse4a) ;;
    *) echo "usage: $0 ps4|host" >&2; exit 2 ;;
esac
mkdir -p "$out/obj" "$out/log"
prelude=port/live/full/full_prelude.h
hle=${FULL_HLE:-1}
hledir=build/full/hle
if [[ "$hle" == 1 && "$config" == release ]]; then
    # Relocated images when they exist (the runtime loads those, so their GOT words are the ones the game sees), else
    # the ExeFS NSOs with the relocations applied by the scanner.
    src_args=(--exefs input/extracted/0100606026F12000/exefs)
    [[ -f build/resume-bulk/main ]] && src_args=(--images build/resume-bulk)
    python3 tools/hle/hle_scan.py --lift "$lift" --out "$hledir" "${src_args[@]}"
else
    hle=0
fi
# A change of flags (FULL_HLE among them) rebuilds everything.
printf '%s\n' "${flags[@]}" -include "$prelude" "FULL_HLE=$hle" > "$out/flags.new"
if ! cmp -s "$out/flags.new" "$out/flags.txt" 2>/dev/null; then mv "$out/flags.new" "$out/flags.txt"; else rm "$out/flags.new"; fi

# Jobs: "<visibility> <source> <object>", largest sources first. The chunks are hidden; the tables keep default
# visibility so <mod>_fn_addrs/_fn_ptrs/_fn_count are exported (the f_* they point at stay hidden).
python3 - "$lift" "$out/obj" > "$out/jobs.txt" <<'PY'
import json, os, sys
lift, obj = sys.argv[1:]
jobs = []
for m in ("main", "subsdk0", "sdk"):
    man = json.load(open(f"{lift}/{m}/manifest.json"))
    for name in man["chunks"]:
        jobs.append(("hidden", f"{lift}/{m}/{name}"))
    jobs.append(("default", f"{lift}/{m}/{man['table']}"))
jobs.sort(key=lambda j: -os.path.getsize(j[1]))
for vis, src in jobs:
    print(vis, src, f"{obj}/{os.path.basename(src)[:-2]}.o")
PY
export out prelude hle hledir
export FLAGS="${flags[*]} -include $prelude"
compile() {
    local vis=$1 src=$2 obj=$3 unit hdr=() dep
    unit=$(basename "$src" .c)
    local deps=("$src" "$out/flags.txt" "$prelude")
    # the unit's HLE sites (tools/hle/hle_scan.py); tables have none
    if [[ "$hle" == 1 && "$vis" == hidden ]]; then
        hdr=("-DFF_HLE_UNIT_H=\"$unit.h\"" -I"$hledir")
        deps+=("$hledir/$unit.h" port/live/full/hle/hle_kinds.h port/live/rt/hle_abi.h)
    fi
    local fresh=1
    [[ -f "$obj" ]] || fresh=0
    for dep in "${deps[@]}"; do [[ $fresh == 1 && "$obj" -nt "$dep" ]] || fresh=0; done
    if [[ $fresh == 1 ]] &&
       ! find references/totk/runtime -maxdepth 1 -name '*.h' -newer "$obj" -print -quit | grep -q .; then return 0; fi
    # shellcheck disable=SC2086
    if clang-21 $FLAGS "${hdr[@]}" -fvisibility="$vis" -c "$src" -o "$obj.tmp" 2> "$out/log/$(basename "$obj" .o).log"; then
        mv "$obj.tmp" "$obj"
    else
        echo "FAILED: $src (see $out/log/$(basename "$obj" .o).log)" >&2; return 1
    fi
}
export -f compile
start=$SECONDS
xargs -P "$jobs" -L 1 bash -c 'compile "$@"' _ < "$out/jobs.txt"
echo "compiled $(wc -l < "$out/jobs.txt") units in $((SECONDS - start)) s"

# The library's own entry: ff_full_modules() fills TotK RtModule records (runtime/dispatch.h) for rt_dispatch_init.
clang-21 "${flags[@]}" -fvisibility=hidden -c port/live/full/full_entry.c -o "$out/obj/full_entry.o"
# The fma the prelude calls: hidden, so the lifted code calls it directly. -O2 for this one small unit.
clang-21 "${flags[@]}" -O2 -fvisibility=hidden -c port/live/full/ff_fma.c -o "$out/obj/ff_fma.o"
cut -d' ' -f3 "$out/jobs.txt" | sort > "$out/objects.rsp"
if [[ "$hle" == 1 ]]; then
    # The native routines (-ffreestanding -fno-builtin: no loop may become a memcpy/memset call, the library imports
    # none) and the site table the runtime switches (port/live/rt/hle_ctl.c).
    clang-21 "${flags[@]}" -Iport/live/rt -O2 -ffreestanding -fno-builtin -fvisibility=hidden \
        -c port/live/full/hle/hle_native.c -o "$out/obj/hle_native.o"
    clang-21 "${flags[@]}" -Iport/live/rt -fvisibility=hidden -c "$hledir/table.c" -o "$out/obj/hle_table.o"
    printf '%s\n' "$out/obj/hle_native.o" "$out/obj/hle_table.o" >> "$out/objects.rsp"
fi
# Hot code first: FULL_ORDER (default build/full/order.txt, one f_<address> per line, hottest first; written from a
# profile by tools/hle/hot_order.py) places those functions together at the start of .text, so the code a frame runs
# shares pages and cache lines instead of being spread over the whole library. Without the file the order is the
# objects' (each function has its own section: -ffunction-sections).
order=${FULL_ORDER:-build/full/order.txt}
link_order=()
[[ -s "$order" ]] && link_order=(--symbol-ordering-file="$order" --no-warn-symbol-ordering) &&
    echo "link order: $(wc -l < "$order") hot functions first ($order)"
start=$SECONDS
ld.lld-21 -shared -z separate-code -z max-page-size=0x4000 -z now --hash-style=sysv "${link_order[@]}" \
    -o "$out/game_full.so.tmp" "$out/obj/full_entry.o" "$out/obj/ff_fma.o" @"$out/objects.rsp"
mv "$out/game_full.so.tmp" "$out/game_full.so"
echo "linked $out/game_full.so in $((SECONDS - start)) s"
python3 tools/full_report.py "$out/game_full.so" | tee "$out/report.txt"

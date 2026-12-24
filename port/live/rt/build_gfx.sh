#!/usr/bin/env bash
# Builds the graphics layer (port/live/rt/gfx: the TotK Recomp NVN front end and the Vulkan back end) and links
# build/live-linux/ffrs_live_gfx from it, the runtime objects build_rt.sh compiled (build/live-linux/rt/*.o) and the
# lifted objects (build/live-linux/obj). The lift is not rebuilt. boot.c is compiled again here with FF_GFX so its
# nvnBootstrapLoader hook can hand the game the host NVN procs (FF_NVN=vulkan or FF_NVN=nullgpu).
# Needs clang-21 (or CC), ld.lld and libvulkan.so.1 (loaded at run time with dlopen; no development package needed).
# Shaders: gfx/shaders/*.{vert,frag,comp} are compiled to SPIR-V headers on Windows (glslangValidator of the Vulkan
# SDK) and checked in as gfx/*_spv.h, so this script needs no shader compiler.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
RT="$ROOT/port/live/rt"
GFX="$RT/gfx"
OUT="${FF_OUT:-$ROOT/build/live-linux}"   # as build_rt.sh
LIFTED_OBJ="${FF_LIFTED_OBJ:-$OUT/obj}"
CC="${CC:-clang-21}"
mkdir -p "$OUT/gfx"
FLAGS=(-O2 -g -std=gnu11 -march=x86-64-v2 -fno-strict-aliasing -Wall -Wno-unused-function -Wno-unused-parameter
       -Wno-unused-variable -Wno-unused-but-set-variable -Wno-missing-braces -Wno-psabi -I "$GFX" -I "$GFX/third_party" -I "$RT"
       -I "$ROOT/build/lifted" -DVK_NO_PROTOTYPES)
objs=()
fail=0
hdrs=("$GFX"/*.h "$GFX"/framegen/*.h "$RT/rt.h" "$RT/platform.h" "$RT"/diag/*.h "$RT"/diag/*.inc)   # (diag/vk_diag*.inc: in vk_backend.c)
newest_hdr="$(ls -t "${hdrs[@]}" | head -1)"
for src in "$GFX"/*.c "$GFX"/framegen/*.c; do   # (framegen/: frame generation, gfx/framegen/framegen.h)
    name="$(basename "$src" .c)"
    obj="$OUT/gfx/$name.o"
    objs+=("$obj")
    if [[ "$obj" -nt "$src" && "$obj" -nt "$newest_hdr" ]]; then continue; fi
    echo "cc gfx/$name.c"
    "$CC" "${FLAGS[@]}" -c "$src" -o "$obj" || fail=1
done
# boot.c with the graphics hook compiled in
bootobj="$OUT/gfx/boot_gfx.o"
if ! [[ "$bootobj" -nt "$RT/boot.c" && "$bootobj" -nt "$RT/rt.h" ]]; then
    echo "cc boot.c (FF_GFX)"
    "$CC" "${FLAGS[@]}" -DFF_GFX=1 -c "$RT/boot.c" -o "$bootobj" || fail=1
fi
[[ $fail == 0 ]] || { echo "gfx compile failed"; exit 1; }
# runtime objects from build_rt.sh, without its boot.o
rtobjs=()
for o in "$OUT"/rt/*.o; do
    [[ "$(basename "$o")" == boot.o ]] || rtobjs+=("$o")   # ours is boot_gfx.o
done
mapfile -t lifted < <(find "$LIFTED_OBJ" -name '*.o' | sort)
# libavcodec for rt/movie.o, as build_rt.sh found it (rt/movie.libs: one static library per line, or empty)
movie_libs=()
[[ -s "$OUT/rt/movie.libs" ]] && mapfile -t movie_libs < "$OUT/rt/movie.libs"
echo "link: ${#objs[@]} gfx objects, ${#rtobjs[@]} runtime objects, ${#lifted[@]} lifted objects"
"$CC" -fuse-ld=lld -o "$OUT/ffrs_live_gfx" "${objs[@]}" "$bootobj" "${rtobjs[@]}" "${lifted[@]}" "${movie_libs[@]}" -lm -lpthread -ldl \
    -Wl,--no-undefined
ls -la "$OUT/ffrs_live_gfx"

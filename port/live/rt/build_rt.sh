#!/usr/bin/env bash
# Builds the live runtime (port/live/rt/*.c) and links it with the lifted objects build_lift.sh compiled:
# build/live-linux/ffrs_live. Run from anywhere; needs clang-21 (or CC) and ld.lld.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
RT="$ROOT/port/live/rt"
OUT="${FF_OUT:-$ROOT/build/live-linux}"   # FF_OUT: another output folder (the lifted objects stay FF_LIFTED_OBJ)
LIFTED_OBJ="${FF_LIFTED_OBJ:-$OUT/obj}"
CC="${CC:-clang-21}"
mkdir -p "$OUT/rt"
FLAGS=(-O2 -g -std=gnu11 -march=x86-64-v2 -fno-strict-aliasing -Wall -Wno-unused-function
       -Wno-unused-parameter -I "$RT" -I "$ROOT/build/lifted")
# The movie decoder (movie.c) uses libavcodec's VP9 decoder when a static build of it is at $FFMPEG (default
# build/live-linux/ffmpeg-vp9: FFmpeg 7.1.1 configured with --disable-everything --enable-decoder=vp9
# --enable-parser=vp9 --enable-static --enable-pic); without it
# movie.c builds as a stub and movies stay black.
FFMPEG="${FFMPEG:-$OUT/ffmpeg-vp9}"
MOVIE_FLAGS=() MOVIE_LIBS=()
if [[ -f "$FFMPEG/lib/libavcodec.a" && -f "$FFMPEG/lib/libavutil.a" ]]; then
    MOVIE_FLAGS=(-DFF_MOVIE_AVCODEC=1 -isystem "$FFMPEG/include")
    MOVIE_LIBS=("$FFMPEG/lib/libavcodec.a" "$FFMPEG/lib/libavutil.a")
else
    echo "no libavcodec at $FFMPEG: movies without picture"
fi
# rt/movie.libs: the libraries movie.o needs (build_gfx.sh links them too); rewritten only on a change, which
# recompiles movie.c
want="$(printf '%s\n' "${MOVIE_LIBS[@]}")"
[[ -f "$OUT/rt/movie.libs" && "$(cat "$OUT/rt/movie.libs")" == "$want" ]] || printf '%s' "$want" > "$OUT/rt/movie.libs"
objs=()
fail=0
newest_hdr="$(ls -t "$RT"/*.h "$RT"/diag/*.h | head -1)"   # rt.h, ipc.h, platform.h, services_host.h, diag/diag.h ...
for src in "$RT"/*.c "$RT"/diag/*.c; do   # (diag/: diagnostics, diag/diag.h)
    [[ "$src" == *_ps4.c ]] && continue   # PS4-only files (port/live/ps4/build.sh builds those)
    name="$(basename "$src" .c)"
    obj="$OUT/rt/$name.o"
    objs+=("$obj")
    extra=()
    [[ "$name" == movie ]] && extra=("${MOVIE_FLAGS[@]}")
    if [[ "$obj" -nt "$src" && "$obj" -nt "$newest_hdr" && ( "$name" != movie || "$obj" -nt "$OUT/rt/movie.libs" ) ]]; then
        continue
    fi
    echo "cc $name.c"
    "$CC" "${FLAGS[@]}" "${extra[@]}" -c "$src" -o "$obj" || fail=1
done
[[ $fail == 0 ]] || { echo "runtime compile failed"; exit 1; }
mapfile -t lifted < <(find "$LIFTED_OBJ" -name '*.o' | sort)
echo "link: ${#objs[@]} runtime objects, ${#lifted[@]} lifted objects"
"$CC" -fuse-ld=lld -o "$OUT/ffrs_live" "${objs[@]}" "${lifted[@]}" "${MOVIE_LIBS[@]}" -lm -lpthread -Wl,--no-undefined
ls -la "$OUT/ffrs_live"

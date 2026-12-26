#!/usr/bin/env bash
# Build the FF Resonance live runtime for the PS4 (title FFRL00001) in WSL and package it.
#   bash port/live/ps4/build.sh [nogfx|gfx] [clean]
# nogfx (default): the runtime without the graphics layer; the game boots to nvnBootstrapLoader and stops there (or
#   goes on without NVN with FF_NVN=null / park in env.txt), like build/live-linux/ffrs_live.
# gfx: adds port/live/rt/gfx (RADV through ps4-kit) with FF_GFX, like ffrs_live_gfx.
# Toolchain: ps4-kit (~/ps4-kit, clang 21, OpenOrbis libkernel, the kit's runtime: heap, lazy thread stacks, crash
# log) and its prebuilt RADV. Sources are copied into the kit's build tree ($PSB/build/ffrl-live-<variant>): the kit's
# flags break on a space in the project's path.
# Output: build/live-ps4/v<version>/ (package, ELF for symbolizing, OELF, SHA-256) and
# build/live-ps4/upload/ (what must be on the console under /data/FFRL, port/live/ps4/upload_manifest.sh; nothing is
# sent anywhere).
# Environment: FFRL_VERSION (01.00), FFRL_PKG_LIB=1 puts game_full.so into the package (/app0) instead of expecting it
# in /data/FFRL, FFRL_LIB (default build/full/ps4/game_full.so, built by tools/full_build.sh ps4).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
VARIANT="${1:-nogfx}"
[[ "$VARIANT" == nogfx || "$VARIANT" == gfx ]] || { echo "usage: build.sh [nogfx|gfx] [clean]" >&2; exit 2; }
[ -e "$HOME/ps4-kit" ] || { echo "missing ~/ps4-kit (ps4-kit/scripts/seed-build-tree.sh)" >&2; exit 1; }
# FFRL links its own copy of the kit's graphics driver (ffrl-driver.patch beside this file, on the kit's Mesa commit 0ef05ef:
# later commits of the kit change the driver): ~/ffrl-mesa, where it exists.
FFRL_MESA="$HOME/ffrl-mesa/build"
if [ "$VARIANT" = gfx ] && [ -z "${PS4_MESA_BUILD:-}" ] && [ -f "$FFRL_MESA/src/amd/vulkan/libvulkan_radeon.a" ]; then
    export PS4_MESA_BUILD="$FFRL_MESA"
fi
source "$HOME/ps4-kit/toolchain/env.sh"
export PATH="$PSB/host-tools/bin:$PATH"
need cmake ninja readelf python3 sha256sum

VERSION="${FFRL_VERSION:-01.00}"
TITLE_ID=FFRL00001
LIB="${FFRL_LIB:-$ROOT/build/full/ps4/game_full.so}"
B="$PSB/build/ffrl-live-$VARIANT"
OUT="$ROOT/build/live-ps4/v$VERSION"
[ "${2:-}" = clean ] && rm -rf "$B"
if [ "$VARIANT" = gfx ]; then
    echo "driver: $PS4_MESA_BUILD"
    [ -f "$PS4_MESA_BUILD/src/amd/vulkan/libvulkan_radeon.a" ] || {
        echo "no prebuilt RADV at $PS4_MESA_BUILD (run ps4-kit/gpu/build-mesa.sh)" >&2; exit 1; }
fi

# ---- sources
mkdir -p "$B/src/rt" "$B/src/ps4" "$B/src/lifted" "$B/logs" "$OUT"
rsync -a --delete --include='*/' --include='*.c' --include='*.h' --include='*.inc' --exclude='*' \
    "$ROOT/port/live/rt/" "$B/src/rt/"
rsync -a --delete "$HERE/" "$B/src/ps4/"
cp "$ROOT/port/live/elf_loader.c" "$ROOT/port/live/elf_loader.h" "$B/src/"
cp "$ROOT/build/lifted/layout.h" "$B/src/lifted/"
cp "$HERE/CMakeLists.txt" "$B/src/"

# ---- compile and link
GFX=OFF; [ "$VARIANT" = gfx ] && GFX=ON
# (both named: an earlier configure of $B keeps the driver it was made with in its cache)
MESA_SRC="$PSB/src/mesa"; [ "$PS4_MESA_BUILD" = "$FFRL_MESA" ] && MESA_SRC="$HOME/ffrl-mesa/src"
ps4_cmake -S "$B/src" -B "$B/cmake" -G Ninja -DFFRL_GFX=$GFX -DFFRL_VERSION="$VERSION" \
    -DPS4_MESA_BUILD="$PS4_MESA_BUILD" -DPS4_MESA_SRC="$MESA_SRC" > "$B/logs/configure.log" 2>&1 \
    || { tail -30 "$B/logs/configure.log"; exit 1; }
ninja -C "$B/cmake" -j"$JOBS" > "$B/logs/build.log" 2>&1 \
    || { grep -E "error|undefined|missing module" "$B/logs/build.log" | head -40; exit 1; }
grep -E "warning:" "$B/logs/build.log" | grep -v "/ps4-kit/" | sort -u | head -20 || true

ELF="$B/cmake/ffrl_live"
# The loader charges every PT_LOAD (code, data, .bss) to the title's flexible memory budget (~443 MiB, with the
# kit's heap in the system pool and file mmaps on top): keep the eboot under 384 MiB (homebrew/ps4/build.sh).
load_bytes=$(readelf -lW "$ELF" | python3 -c 'import sys; print(sum(int(f[5],16) for f in map(str.split,sys.stdin) if f[:1]==["LOAD"]))')
echo "eboot PT_LOAD memory: $((load_bytes/1048576)) MiB ($load_bytes bytes, limit 384 MiB)"
(( load_bytes < 384*1048576 )) || { echo "eboot too large for the flexible memory budget" >&2; exit 1; }

# ---- package: the eboot and the small files the runtime reads from /app0 (main.c FF_PS4 defaults)
STAGE="$B/stage"
rm -rf "$STAGE"
mkdir -p "$STAGE/sce_sys" "$STAGE/romfs" "$STAGE/exefs" "$STAGE/ipc"
cp "$B/cmake/ffrl_live_eboot/eboot.bin" "$STAGE/eboot.bin"
# The icon is not in the repository: put your own at port/live/ps4/icon0.png or name one in FFRL_ICON (512x512, 24-bit PNG
# without alpha: the console shows nothing else). Without one the OpenOrbis sample's icon is used.
ICON="${FFRL_ICON:-$HERE/icon0.png}"
[ -f "$ICON" ] || ICON="$OPENORBIS/samples/dialogs/sce_sys/icon0.png"
cp "$ICON" "$STAGE/sce_sys/icon0.png"
cp "$ROOT/build/live-linux/romfs/romfs_index.bin" "$STAGE/romfs/"   # 2 KiB: the RomFS layout (make_romfs_index.py)
EXEFS="$ROOT/input/extracted/0100606026F12000/exefs"
cp "$EXEFS/main.npdm" "$STAGE/exefs/"
for m in main subsdk0 sdk; do head -c 4096 "$EXEFS/$m" > "$STAGE/exefs/$m"; done   # only the NSO headers are read
CONFORMANCE="$ROOT/build/live-linux/ipc_ref/conformance.bin"   # optional: FF_IPC_SELFTEST=/app0/ipc/conformance.bin
[ ! -f "$CONFORMANCE" ] || cp "$CONFORMANCE" "$STAGE/ipc/"
cp "$HERE/env.txt.example" "$STAGE/env.txt"
# The game's button pictures as PS4 buttons (tools/ps4_buttons/make_buttons.py; rt/buttons.c). FFRL_BUTTONS=0: without.
BUTTONS="${FFRL_BUTTONS:-$ROOT/build/ffrl_buttons.bin}"
if [ "$BUTTONS" != 0 ]; then
    [ -f "$BUTTONS" ] || { echo "no button pictures at $BUTTONS (tools/ps4_buttons/make_buttons.py; FFRL_BUTTONS=0: without)" >&2; exit 1; }
    cp "$BUTTONS" "$STAGE/buttons.bin"
fi
if [ "$VARIANT" = gfx ]; then
    # The translated shaders (tools/make_shader_pack.py pack): the PS4 never runs the translator; misses fall back
    # to the debug shader and are dumped to /data/FFRL00001/shader-miss for tools/make_shader_pack.py misses.
    PACK="${FFRL_SHADER_PACK:-$ROOT/build/ffrs_shaders.pack}"
    [ -f "$PACK" ] || { echo "no shader pack at $PACK (tools/make_shader_pack.py pack)" >&2; exit 1; }
    cp "$PACK" "$STAGE/ffrs_shaders.pack"
    PIPELINES="${FFRL_PIPELINES:-$ROOT/build/ffrl_pipelines.nxj}"
    if [ -f "$PIPELINES" ]; then cp "$PIPELINES" "$STAGE/pipelines.nxj"
    else rm -f "$STAGE/pipelines.nxj"; fi
    # Which shaders the game's container holds where, and the pipelines they are for (tools/nx2jaguar_ahead.py): made in
    # the background once the game has loaded them (gfx/pipe_ahead.c). Without it nothing is made ahead that way.
    AHEAD="${FFRL_AHEAD:-$ROOT/build/ffrl_pipelines.nxa}"
    if [ -f "$AHEAD" ]; then cp "$AHEAD" "$STAGE/pipelines.nxa"
    elif [ "$AHEAD" != 0 ]; then echo "no table at $AHEAD (tools/nx2jaguar_ahead.py; FFRL_AHEAD=0: without)" >&2; exit 1; fi
    # Those pipelines as this driver compiles them (tools/driver_pc/make_driver_cache.sh, run after any change of the
    # driver, the shaders or the recipes): the console reads them instead of compiling. FFRL_DRIVER_CACHE=0: without.
    CACHE="${FFRL_DRIVER_CACHE:-$ROOT/build/driver-cache}"
    if [ "$CACHE" != 0 ]; then
        [ -f "$CACHE.foz" ] && [ -f "${CACHE}_idx.foz" ] && [ -f "$CACHE.txt" ] || {
            echo "no driver cache at $CACHE.foz (tools/driver_pc/make_driver_cache.sh; FFRL_DRIVER_CACHE=0: without)" >&2; exit 1; }
        made() { sed -n "s/^$1 //p" "$CACHE.txt" | tr -d '\r'; }
        [ "$(made driver)" = "$(bash "$ROOT/tools/driver_pc/build.sh" "$PS4_MESA_BUILD" sum)" ] || {
            echo "$CACHE.foz was made by other driver code than $PS4_MESA_BUILD: make it again" >&2; exit 1; }
        [ "$(made shaders)" = "$(sha256sum < "$PACK" | cut -c1-64)" ] && [ "$(made recipes)" = "$(sha256sum < "$PIPELINES" | cut -c1-64)" ] \
            || { echo "$CACHE.foz was made from other shaders or recipes than $PACK and $PIPELINES (FFRL_CACHE_MISMATCH=1: package anyway)" >&2
                 [ "${FFRL_CACHE_MISMATCH:-0}" = 1 ] || exit 1; }
        MORE=(); [ ! -f "$CACHE-more.foz" ] || MORE=("$CACHE-more.foz" "$CACHE-more_idx.foz")
        [ "$(made files)" = "$(cat "$CACHE.foz" "${CACHE}_idx.foz" "${MORE[@]}" | sha256sum | cut -c1-64)" ] || {
            echo "$CACHE.foz and its index are not the pair that was made together: make them again" >&2; exit 1; }
        cp "$CACHE.foz" "$STAGE/driver-cache.foz"
        cp "${CACHE}_idx.foz" "$STAGE/driver-cache_idx.foz"
        if [ -f "$CACHE-more.foz" ]; then
            cp "$CACHE-more.foz" "$STAGE/driver-cache-more.foz"
            cp "$CACHE-more_idx.foz" "$STAGE/driver-cache-more_idx.foz"
        fi
        [ ! -f "$STAGE/pipelines.nxa" ] || [ -f "$STAGE/driver-cache-more.foz" ] || {
            echo "$AHEAD is packaged but $CACHE has no -more file: the console would compile its pipelines (make_driver_cache.sh with MORE=)" >&2; exit 1; }
    fi
    # Active defaults of the gfx package (/data/FFRL00001/env.txt is read first and overrides them).
    # FF_GFX_PLACED: 0, the copying path, until a console run confirms placed maps over the runtime's direct memory
    # (memory.c mem_guest_rebind / platform_ps4.c plat_guest_rebind, 01.05). FFRL_GFX_PLACED=map packages them on;
    # FF_GFX_PLACED=map in /data/FFRL00001/env.txt (or gfx_placed in the quick menu's settings) tries them without
    # a new package.
    # Conservative UE visibility shortcut. FF_GFX_PREDICT_BOXES=0 restores exact samples.
    printf 'FF_GFX_PREDICT_BOXES=%s\n' "${FFRL_PREDICT_BOXES:-1}" >> "$STAGE/env.txt"
    printf '\n# gfx package defaults\nFF_NVN=vulkan\nFF_GFX_PLACED=%s\n' "${FFRL_GFX_PLACED:-0}" >> "$STAGE/env.txt"
fi
if [ "${FFRL_PKG_LIB:-0}" = 1 ]; then cp "$LIB" "$STAGE/game_full.so"; fi
NAME="FFRL-Live-$VARIANT-v$VERSION.pkg"
# param.sfo ATTRIBUTE (ps4-kit make-pkg.sh): 0x2 (Cross confirms). The PS4 Pro's Neo mode (0x800000) is not asked for:
# it hands the app the Pro's 36-CU GPU, which the kit's RADV does not describe. A Pro runs
# the package as a PS4, at ~2130 MHz with Boost Mode on (Settings > System). FFRL_NEO=1 asks for Neo mode anyway
# (an experiment: the boot log's "[ps4] machine:" line says what the console granted).
SFO_ATTR=0x2
[ "${FFRL_NEO:-0}" = 1 ] && SFO_ATTR=0x800002
PKG="$(NO_RIGHT_SPRX=1 SFO_ATTRIBUTE="$SFO_ATTR" bash "$PS4_KIT/scripts/make-pkg.sh" "$STAGE" "$TITLE_ID" \
    "FF Resonance Live" "$VERSION" FFRLLIVE "$B/pkg" | tail -1)"
cp "$PKG" "$OUT/$NAME"
cp "$ELF" "$OUT/ffrl_live-$VARIANT.elf"
cp "$B/cmake/ffrl_live_eboot/ffrl_live.oelf" "$OUT/ffrl_live-$VARIANT.oelf"
( cd "$OUT" && sha256sum "$NAME" > "$NAME.sha256" )
ls -la "$OUT"
cat "$OUT/$NAME.sha256"

# ---- what the console needs besides the package (listed, not sent)
FFRL_PKG_LIB="${FFRL_PKG_LIB:-0}" FFRL_LIB="$LIB" bash "$HERE/upload_manifest.sh"

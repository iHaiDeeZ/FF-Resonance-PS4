#!/usr/bin/env bash
# Build the FF Resonance Vulkan probe (title FFRV00001) in WSL and package it.
#   bash homebrew/ps4/vkprobe/build.sh [clean]
# Reuses ps4-kit's prebuilt RADV (~/ps4kit-build/build/mesa, gpu/build-mesa.sh) and its runtime, WSI and
# packaging script. Sources are copied into the WSL build tree first: the kit's toolchain flags break on a
# space in the project's path. Output: build/vkprobe/v<version>/ (package, ELF, OELF, SHA-256).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
[ -e "$HOME/ps4-kit" ] || { echo "missing ~/ps4-kit (ps4-kit/scripts/seed-build-tree.sh)" >&2; exit 1; }
source "$HOME/ps4-kit/toolchain/env.sh"
export PATH="$PSB/host-tools/bin:$PATH"
need cmake ninja readelf python3

VERSION="${VKPROBE_VERSION:-01.00}"
TITLE_ID=FFRV00001
B="$PSB/build/ffr-vkprobe"
OUT="$ROOT/build/vkprobe/v$VERSION"
[ "${1:-}" = clean ] && rm -rf "$B"
[ -f "$PS4_MESA_BUILD/src/amd/vulkan/libvulkan_radeon.a" ] || {
    echo "no prebuilt RADV at $PS4_MESA_BUILD (run ps4-kit/gpu/build-mesa.sh)" >&2; exit 1; }

mkdir -p "$B/src" "$B/logs" "$OUT"
cp "$HERE/main.cpp" "$HERE/CMakeLists.txt" "$B/src/"
ps4_cmake -S "$B/src" -B "$B/cmake" -G Ninja -DVKPROBE_VERSION="$VERSION" > "$B/logs/configure.log" 2>&1 \
    || { tail -30 "$B/logs/configure.log"; exit 1; }
ninja -C "$B/cmake" -j"$JOBS" > "$B/logs/build.log" 2>&1 \
    || { grep -E "error|undefined|warning: .*missing" "$B/logs/build.log" | head -40; exit 1; }
grep -E "warning:" "$B/logs/build.log" | grep -v "/ps4-kit/" | head -20 || true

ELF="$B/cmake/vkprobe"
# The loader charges every PT_LOAD (code, data, .bss) to the title's flexible memory budget (~443 MiB with
# private file mmaps); RADV is linked statically into the eboot.
load_bytes=$(readelf -lW "$ELF" | python3 -c 'import sys; print(sum(int(f[5],16) for f in map(str.split,sys.stdin) if f[:1]==["LOAD"]))')
echo "eboot PT_LOAD memory: $((load_bytes/1048576)) MiB ($load_bytes bytes)"
(( load_bytes < 384*1048576 )) || { echo "eboot too large for the flexible memory budget" >&2; exit 1; }

STAGE="$B/stage"
rm -rf "$STAGE"
mkdir -p "$STAGE/sce_sys"
cp "$B/cmake/vkprobe_eboot/eboot.bin" "$STAGE/eboot.bin"
cp "$OPENORBIS/samples/dialogs/sce_sys/icon0.png" "$STAGE/sce_sys/"
PKG="$(NO_RIGHT_SPRX=1 bash "$PS4_KIT/scripts/make-pkg.sh" "$STAGE" "$TITLE_ID" "FF Resonance Vulkan Probe" "$VERSION" \
    FFRVKPROBE "$B/pkg" | tail -1)"
NAME="FFR-VkProbe-v$VERSION.pkg"
cp "$PKG" "$OUT/$NAME"
cp "$ELF" "$OUT/vkprobe.elf"
cp "$B/cmake/vkprobe_eboot/vkprobe.oelf" "$OUT/vkprobe.oelf"
( cd "$OUT" && sha256sum "$NAME" > "$NAME.sha256" )
ls -la "$OUT"
cat "$OUT/$NAME.sha256"

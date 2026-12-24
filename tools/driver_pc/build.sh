#!/usr/bin/env bash
# build.sh <Mesa build folder, e.g. ~/ffrl-mesa/build> <out.so>   links the PS4 build of the driver into a Linux library: shim.c
# build.sh <Mesa build folder> sum                               prints the sum of the driver's code (every object linked)
# The shader cache's own identity does not see a change of the driver's compiler (its build id is kept, so that consoles
# keep their caches): the packaged cache carries this sum and the package's build compares it (port/live/ps4/build.sh).
set -euo pipefail
B="$(realpath "$1")/src"; OUT="$(realpath -m "$2")"; HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
V="${CLANG_VER:-21}"; SYS="${PS4_SYSROOT:-$HOME/ps4kit-build/sysroot}"; OPENORBIS="${OPENORBIS:-/opt/pacbrew/ps4/openorbis}"
W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
LIBS=(amd/vulkan/libvulkan_radeon.a amd/common/libamd_common.a amd/compiler/libaco.a amd/addrlib/libaddrlib.a vulkan/util/libvulkan_util.a
    compiler/spirv/libvtn.a compiler/nir/libnir.a compiler/libcompiler.a util/libxmlconfig.a util/libmesa_util.a util/libmesa_util_simd.a
    util/libmesa_util_clflush.a util/libmesa_util_clflushopt.a util/libparson.a util/blake3/libblake3.a c11/impl/libmesa_util_c11.a)
ld.lld-$V -r -m elf_x86_64 -o "$W/drv.o" --whole-archive "${LIBS[@]/#/$B/}"
if [ "$2" = sum ]; then sha256sum < "$W/drv.o" | cut -c1-64; exit 0; fi
# The console's own C library for what its results decide in a shader: constants folded by the compiler, the order of a sort
C=(pow powf exp2 exp2f sin sinf cos cosf log2 log2f log10 fma fmaf frexp frexpf ldexp ldexpf lroundf qsort)
ld.lld-$V -r -m elf_x86_64 -o "$W/c.o" "${C[@]/#/--undefined=}" "$OPENORBIS/lib/libc.a"
llvm-objcopy-$V --prefix-symbols=ps4c_ "$W/c.o"
echo "the C library's part still needs: $(llvm-nm-$V -u "$W/c.o" | awk '{print $2}' | tr '\n' ' ')"
R=(); for s in "${C[@]}"; do R+=(--redefine-sym "$s=ps4c_$s"); done
for s in open stat fstat fstatat mkdir opendir newlocale sysctl pthread_set_name_np malloc calloc realloc posix_memalign free strdup strndup; do R+=(--redefine-sym "$s=drv_$s"); done
llvm-objcopy-$V "${R[@]}" "$W/drv.o"
clang-$V -O2 -fPIC -fvisibility=hidden -Wall -c "$HERE/shim.c" -o "$W/shim.o"
echo '{ global: vkGetInstanceProcAddr; ps4drv_heap; ps4drv_heap_report; ps4drv_shader_cache; local: *; };' > "$W/map"
clang-$V -shared -fuse-ld=lld -o "$OUT" "$W/drv.o" "$W/c.o" "$W/shim.o" "$SYS/lib/libc++.a" "$SYS/lib/libc++abi.a" -Wl,-Bsymbolic -Wl,--version-script="$W/map" \
    -Wl,-z,notext -lz -lm -lpthread -ldl -Wl,--no-undefined
ls -la "$OUT"

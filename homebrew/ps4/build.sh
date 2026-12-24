#!/usr/bin/env bash
set -euo pipefail
root=$(pwd)
ssbu="$root/references/SSBU"
export OO_PS4_TOOLCHAIN=${OPENORBIS:-/opt/pacbrew/ps4/openorbis}
sdk="$OO_PS4_TOOLCHAIN"
mkdir -p "$root/build"
work=$(mktemp -d "$root/build/ffrs-build.XXXXXXXX")
readonly work
trap '[[ "$work" == "$root"/build/ffrs-build.???????? ]] && rm -rf -- "$work"' EXIT
stage="$work/stage"
out="$root/build/hello-switch/v01.02"
title_id=NXHW00001
title="Switch Homebrew Hello World"
version=01.02
label=SWITCHHELLOWORLD
defs=()
extra=()
video_lib=()
if [[ ${1:-} == init ]]; then
    title_id=FFRS00001
    title="FF Resonance Init Test"
    version=01.46
    label=FFRSCPUTEST
    out="$root/build/ff-probe/v$version"
    defs=(-DFF_VIDEO -DAPP_LOG='"/data/FFRS00001-launch.log"' -DAPP_ENTRY='"01.46 main entered"' -DBUILD_MESSAGE=ff_init_probe)
    # Package the exact translation already exercised by check_init.sh when supplied.
    if [[ -n ${2:-} ]]; then
        prepared=$2
        grep -Eq '^#define SDK_START 1[[:space:]]*$' "$prepared/init_layout.h"
        grep -q '^#define BULK_STAGE 1' "$prepared/init_layout.h"
        cp "$prepared"/{main,subsdk0,sdk,rom.bin,entry.inc,init_layout.h,parts.list} "$work/"
        while read -r part; do
            [[ "$part" =~ ^lift_[0-9]+\.c$ ]]
            cp "$prepared/$part" "$work/"
        done < "$work/parts.list"
    else
        python3 port/prepare_init.py "$work" --fast --compact --bulk-recomp
    fi
    mkdir -p "$stage/modules"
    mv "$work"/{main,subsdk0,sdk,rom.bin} "$stage/modules/"
    cp port/init_probe.c "$work/message.c"
    cp port/physical_map.h "$work/"
elif [[ ${1:-} == memprobe ]]; then
    # Executable-memory probe for the live runtime. MEMPROBE_PAID/MEMPROBE_AUTHINFO select the
    # program authority (the default PAID as above, or SSBU's system PAID with its auth info).
    title_id=${MEMPROBE_TITLE:-FFRM00001}
    # v01.03: address-space probes P1-P9 (docs/live-runtime-plan.md); the v01.01 executable
    # memory tests sit behind MEMPROBE_EXEC_TESTS in memprobe.c. A folder of its own per
    # version, so loadtest's package (same title, same file name) is not overwritten.
    title="FF Resonance Memory Probe ${title_id: -1}"
    version=01.03
    label=FFRSMEMPROBE
    out="$root/build/memprobe/$title_id/v$version"
    defs=(-DAPP_LOG="\"/data/$title_id-memprobe.log\"" -DAPP_ENTRY='"memprobe 01.03 entered"' -DBUILD_MESSAGE=ff_mem_probe)
    cp homebrew/ps4/memprobe.c "$work/message.c"
elif [[ ${1:-} == loadtest ]]; then
    # Live runtime: port/live/elf_loader.c loads a generated shared object from /app0/modules
    # into direct memory and runs it. Same title as the memory probe, next version.
    title_id=FFRM00001
    title="FF Resonance Memory Probe 1"
    version=01.02
    label=FFRSMEMPROBE
    out="$root/build/memprobe/$title_id"
    defs=(-DAPP_LOG='"/data/FFRM00001-memprobe.log"' -DAPP_ENTRY='"loadtest 01.02 entered"' -DBUILD_MESSAGE=ff_loader_test)
    python3 port/live/gen_blobtest.py "$work/blobtest.c" "$work/blobtest_expected.h" 40000
    cp port/live/loader_test.c "$work/message.c"
elif [[ ${1:-} == ff ]]; then
    title_id=FFRS00001
    title="FF Resonance CPU Test"
    version=01.02
    label=FFRSCPUTEST
    out="$root/build/ff-probe/v$version"
    defs=(-DAPP_LOG='"/data/FFRS00001-launch.log"' -DAPP_ENTRY='"01.02 main entered"' -DBUILD_MESSAGE=ff_probe)
    python3 port/select_probe.py > "$work/message.c"
    extra=("$work/probe.o")
else
    python3 homebrew/ps4/lift_message.py > "$work/message.c"
fi
mkdir -p "$stage/sce_sys" "$out"
flags=(-target x86_64-pc-freebsd12-elf -march=btver2 -O2 -fPIC -funwind-tables --sysroot="$sdk" -isystem "$sdk/include" -Ireferences/totk/runtime)
if [[ ${1:-} == init ]]; then
    clang-21 "${flags[@]}" -DFF_HD -c homebrew/ps4/video.c -o "$work/video.o"
    extra+=("$work/video.o")
    video_lib=(-lSceVideoOut)
    if [[ ${FF_STATIC_CODE:-0} == 1 ]]; then
        # The translated code linked into the eboot (counts against its flexible-memory budget).
        python3 port/compile_parts.py "$work" "${flags[@]}"
        while read -r part; do extra+=("$work/${part%.c}.o"); done < "$work/parts.list"
    else
        # Live runtime layout: the translated blocks and their dispatcher form modules/game.so,
        # which port/live/elf_loader.c loads into direct memory at startup. The eboot keeps
        # the runtime and exports what game.so imports (port/live/gen_exports.py).
        # Translated code at -O1 -fno-strict-aliasing by default, TotK's level for lifted code
        # (FF_PART_OPT=O2 also passes the Linux check; it builds slower and larger code).
        FF_PART_OPT=${FF_PART_OPT:-O1} python3 port/compile_parts.py "$work" "${flags[@]}" -fvisibility=hidden
        clang-21 "${flags[@]}" -fvisibility=hidden -I"$work" -c port/live/game_entry.c -o "$work/game_entry.o"
        parts=()
        while read -r part; do parts+=("$work/${part%.c}.o"); done < "$work/parts.list"
        ld.lld-21 -shared -z separate-code -z max-page-size=0x4000 -z now --hash-style=sysv \
            -o "$stage/modules/game.so" "$work/game_entry.o" "${parts[@]}"
        python3 port/live/gen_exports.py "$stage/modules/game.so" "$work/exports.c"
        clang-21 "${flags[@]}" -c "$work/exports.c" -o "$work/exports.o"
        clang-21 "${flags[@]}" -Iport/live -c port/live/elf_loader.c -o "$work/elf_loader.o"
        extra+=("$work/exports.o" "$work/elf_loader.o")
        flags+=(-DFF_LOADED_CODE -Iport/live)
    fi
fi
if [[ ${1:-} == loadtest ]]; then
    mkdir -p "$stage/modules"
    # The loaded library: position independent, code on its own 16 KiB pages, eager binding.
    clang-21 -target x86_64-pc-freebsd12-elf -march=btver2 -O2 -fPIC -fvisibility=hidden -ffreestanding \
        -c "$work/blobtest.c" -o "$work/blobtest.o"
    ld.lld-21 -shared -z separate-code -z max-page-size=0x4000 -z now --hash-style=sysv \
        -o "$stage/modules/blobtest.so" "$work/blobtest.o"
    clang-21 "${flags[@]}" -Iport/live -c port/live/elf_loader.c -o "$work/elf_loader.o"
    extra+=("$work/elf_loader.o")
    flags+=(-Iport/live -I"$work")
fi
clang-21 "${flags[@]}" "${defs[@]}" -c homebrew/ps4/main.c -o "$work/main.o"
clang-21 "${flags[@]}" -c "$work/message.c" -o "$work/message.o"
if [[ ${1:-} == ff ]]; then clang-21 "${flags[@]}" -c port/probe.c -o "$work/probe.o"; fi
ld.lld-21 -m elf_x86_64 -pie --no-dynamic-linker --eh-frame-hdr -T "$ssbu/toolchain/ps4-link.x" -o "$work/hello.elf" --start-group "$sdk/lib/crt1.o" "$sdk/lib/crti.o" "$work/main.o" "$work/message.o" "${extra[@]}" -L"$sdk/lib" -lkernel -lc -lSceLibcInternal -lSceMsgDialog -lSceCommonDialog -lSceSysmodule -lSceSystemService "${video_lib[@]}" "$sdk/lib/crtn.o" --end-group
# The loader charges every PT_LOAD (code, data and .bss) to the title's ~448 MiB
# flexible memory budget and refuses an eboot that does not fit, before main runs.
# Keep room for the libc heap, stacks and system modules.
limit_mib=${FF_EBOOT_LIMIT_MIB:-384}
load_bytes=$(readelf -lW "$work/hello.elf" | python3 -c 'import sys; print(sum(int(f[5],16) for f in map(str.split,sys.stdin) if f[:1]==["LOAD"]))')
echo "eboot PT_LOAD memory: $((load_bytes/1048576)) MiB (limit $limit_mib MiB)"
if (( load_bytes > limit_mib*1048576 )); then
    echo "eboot needs $((load_bytes/1048576)) MiB of flexible memory; the PS4 will refuse to start it" >&2
    exit 1
fi
cp "$work/hello.elf" "$out/probe.elf"
fself=(--paid "${MEMPROBE_PAID:-0x3800000000000011}")
if [[ -n ${MEMPROBE_AUTHINFO:-} ]]; then fself+=(--authinfo "$MEMPROBE_AUTHINFO"); fi
"$sdk/bin/create-fself" -in="$work/hello.elf" -out="$work/hello.oelf" --eboot "$stage/eboot.bin" "${fself[@]}"
cmake -DOELF="$work/hello.oelf" -P "$ssbu/toolchain/check-oelf.cmake"
cp "$sdk/samples/dialogs/sce_sys/icon0.png" "$stage/sce_sys/"
SFO_STYLE=plain NO_RIGHT_SPRX=1 DOLPHIN_PS4_MODULES_DIR=/nonexistent bash "$ssbu/scripts/make-pkg.sh" "$stage" "$title_id" "$title" "$version" "$label" "$out"

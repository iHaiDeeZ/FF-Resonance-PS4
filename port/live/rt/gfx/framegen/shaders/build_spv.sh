#!/usr/bin/env bash
# Compiles the frame generation shaders (framegen/shaders/*.comp) into the SPIR-V headers framegen/<name>_comp_spv.h
# that framegen.c includes, as the other present shaders are (gfx/*_spv.h): glslangValidator of the Vulkan SDK,
# -V --target-env vulkan1.1, Shader capability only (no float16, no int64, no subgroup operations). Run it on Windows
# (Git Bash) or anywhere glslangValidator is on PATH or in $VULKAN_SDK/Bin; the headers are checked in, so the
# builds need no shader compiler. spirv-val checks each module when the SDK has it.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="$(dirname "$HERE")"
GLS="$(command -v glslangValidator || true)"
[ -n "$GLS" ] || GLS="$(ls "${VULKAN_SDK:-/c/VulkanSDK/1.4.363.0}"/Bin/glslangValidator* 2>/dev/null | head -1)"
VAL="$(dirname "$GLS")/spirv-val"
[ -x "$VAL" ] || VAL="$(dirname "$GLS")/spirv-val.exe"
cd "$HERE"
for src in *.comp; do
    name="${src%.comp}_comp_spv"
    tmp="$(mktemp -d)"
    "$GLS" -V --target-env vulkan1.1 --vn "$name" -o "$tmp/$name.h" "$src" > "$tmp/log" || { cat "$tmp/log"; exit 1; }
    if [ -x "$VAL" ]; then
        "$GLS" -V --target-env vulkan1.1 -o "$tmp/$name.spv" "$src" > /dev/null
        "$VAL" --target-env vulkan1.1 "$tmp/$name.spv" || { echo "spirv-val: $src"; exit 1; }
        if grep -a -q "Float16\|Int64\|GroupNonUniform" <("$(dirname "$GLS")/spirv-dis${VAL##*spirv-val}" "$tmp/$name.spv" 2>/dev/null | grep "OpCapability"); then
            echo "$src: a capability the PS4 lacks"; exit 1
        fi
    fi
    mv "$tmp/$name.h" "$OUT/$name.h"
    rm -rf "$tmp"
    echo "$src -> framegen/$name.h"
done

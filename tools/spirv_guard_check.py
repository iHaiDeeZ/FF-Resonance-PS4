#!/usr/bin/env python3
"""Checks the NaN guard (port/live/rt/diag/spirv_guard.h, setting diag_nan_guard) on every shader of a shader pack.

  python tools/spirv_guard_check.py [--pack build/ffrs_shaders.pack] [--cc clang] [--work <dir>]

Unpacks the pack's fragment and compute shaders, builds a small C program around spirv_nan_guard, rewrites each shader
and validates original and rewritten module with spirv-val (PATH, or $VULKAN_SDK/Bin). Exit 1 when a module that was
valid before is not valid after. Works on Linux and on Windows (MSYS2 clang, the Vulkan SDK's spirv-val).
"""
import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile

from make_shader_pack import pack_entries

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))

HARNESS = r"""
#include <stdio.h>
#include "spirv_guard.h"
int main(int argc, char **argv) {   /* in out: prints "<guarded writes> <words before> <words after>" or "-" */
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    fseek(f, 0, 2);
    long n = ftell(f);
    fseek(f, 0, 0);
    uint32_t *w = malloc(n);
    if (fread(w, 1, n, f) != (size_t)n) return 2;
    fclose(f);
    uint64_t on = 0;
    uint32_t g = 0;
    uint32_t *o = spirv_nan_guard(w, (uint64_t)n / 4, &on, &g);
    if (!o) { printf("-\n"); return 0; }
    FILE *q = fopen(argv[2], "wb");
    fwrite(o, 4, on, q);
    fclose(q);
    printf("%u %ld %llu\n", g, n / 4, (unsigned long long)on);
    return 0;
}
"""


def unpack(pack, out):
    names, shaders = [], 0
    for key, spv, _ in pack_entries(open(pack, "rb").read()):
        shaders += 1
        w = struct.unpack_from("<%dI" % (len(spv) // 4), spv)
        j, model = 5, None
        while j < len(w):
            op, ln = w[j] & 0xffff, w[j] >> 16
            if not ln or op == 54:
                break
            if op == 15:
                model = w[j + 1]
            j += ln
        if model in (4, 5):   # Fragment, GLCompute
            name = key.hex()[:16] + (".frag" if model == 4 else ".comp") + ".spv"
            open(os.path.join(out, name), "wb").write(spv)
            names.append(name)
    return shaders, names


def spirv_val():
    v = shutil.which("spirv-val")
    if v:
        return v
    sdk = os.environ.get("VULKAN_SDK")
    for c in ([os.path.join(sdk, "Bin", "spirv-val.exe"), os.path.join(sdk, "bin", "spirv-val")] if sdk else []):
        if os.path.exists(c):
            return c
    raise SystemExit("no spirv-val (PATH or $VULKAN_SDK)")


def valid(val, path):
    return subprocess.run([val, "--target-env", "vulkan1.2", path], capture_output=True).returncode == 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pack", default=os.path.join(ROOT, "build", "ffrs_shaders.pack"))
    ap.add_argument("--cc", default=os.environ.get("CC", "clang"))
    ap.add_argument("--work")
    a = ap.parse_args()
    work = a.work or tempfile.mkdtemp(prefix="spirv_guard_")
    src, dst = os.path.join(work, "in"), os.path.join(work, "out")
    os.makedirs(src, exist_ok=True)
    os.makedirs(dst, exist_ok=True)
    total, names = unpack(a.pack, src)
    exe = os.path.join(work, "guard" + (".exe" if os.name == "nt" else ""))
    open(os.path.join(work, "guard.c"), "w").write(HARNESS)
    subprocess.run([a.cc, "-O1", "-I", os.path.join(ROOT, "port", "live", "rt", "diag"), "-o", exe,
                    os.path.join(work, "guard.c")], check=True)
    val = spirv_val()
    rewritten = writes = broken = invalid_before = 0
    for n in names:
        r = subprocess.run([exe, os.path.join(src, n), os.path.join(dst, n)], capture_output=True, text=True).stdout.split()
        if not r or r[0] == "-":
            continue
        rewritten += 1
        writes += int(r[0])
        before = valid(val, os.path.join(src, n))
        after = valid(val, os.path.join(dst, n))
        invalid_before += not before
        if before and not after:
            broken += 1
            print("INVALID after the guard: %s" % n)
    print("%s: %d shaders, %d fragment / compute, %d rewritten (%d writes guarded); %d invalid before; %d broken by the guard"
          % (a.pack, total, len(names), rewritten, writes, invalid_before, broken))
    print("work folder: %s" % work)
    sys.exit(1 if broken else 0)


if __name__ == "__main__":
    main()

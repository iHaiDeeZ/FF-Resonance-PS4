#!/usr/bin/env python3
"""Extracts the recorded startup IPC of hid, vi, audren and audout from build/resume-bulk/init_layout.h into a
binary the runtime's conformance replay reads (FF_IPC_SELFTEST=<file>, port/live/rt/test_ipc_conformance.c).

Every platform_ipc[] exchange on sm: that opens one of those services, and every exchange on a session handle that
came from them (move handles of their replies), is kept with the guest-memory effects (gpu_effects[]) of that step:
parcel and buffer bytes before and after the request, so input buffers can be refilled and output buffers checked.

Format (little-endian): "FFCV", u32 records; per record: u32 step, u32 handle, u32 request[64], u32 reply[64],
u32 effects; per effect: u64 address, u32 size, bytes before[size], bytes after[size] (each padded to 4).

    python3 port/live/rt/make_ipc_vectors.py build/resume-bulk/init_layout.h build/live-linux/ipc_ref/conformance.bin
"""
import re
import struct
import sys

SERVICES = {"hid", "vi:m", "vi:s", "vi:u", "audren:u", "audout:u"}


def table(lines, name, pattern):
    start = next(i for i, l in enumerate(lines) if re.search(r"\b%s\[\]\s*=" % name, l))
    for l in lines[start + 1:]:
        if l.startswith("};"):
            break
        m = re.match(pattern, l)
        if m:
            yield m


def words(text):
    return [int(x, 16) for x in text.split(",") if x.strip()]


def main():
    src, out = sys.argv[1], sys.argv[2]
    lines = open(src, encoding="utf-8", errors="replace").read().split("\n")
    plat = [(int(m.group(1), 16), words(m.group(2)), words(m.group(3)))
            for m in table(lines, "platform_ipc", r"\{(0x[0-9a-f]+),\{([^}]*)\},\{([^}]*)\}\}")]
    effects = {}
    for m in table(lines, "gpu_effects", r"\{(\d+),(0x[0-9a-f]+)ull,(\d+),\{([^}]*)\},\{([^}]*)\}\}"):
        n = int(m.group(3))
        before = bytes(int(x) for x in m.group(4).split(",") if x.strip())[:n]
        after = bytes(int(x) for x in m.group(5).split(",") if x.strip())[:n]
        effects.setdefault(int(m.group(1)), []).append((int(m.group(2), 16), n, before, after))

    tracked, keep = set(), []
    for step, (h, rq, rp) in enumerate(plat):
        if h == 0x102:   # sm: (TIPC GetServiceHandle = type 0x11, name in words 2-3)
            name = struct.pack("<2I", rq[2], rq[3]).rstrip(b"\0").decode("ascii", "replace")
            if (rq[0] & 0xffff) != 0x11 or name not in SERVICES:
                continue
        elif h not in tracked:
            continue
        keep.append(step)
        if rp[1] >> 31:   # special header: copy and move handles
            special = rp[2]
            ncopy, nmove = (special >> 1) & 15, (special >> 5) & 15
            for i in range(nmove):
                tracked.add(rp[3 + ncopy + i])

    blob = bytearray(b"FFCV" + struct.pack("<I", len(keep)))
    for step in keep:
        h, rq, rp = plat[step]
        rq = (rq + [0] * 64)[:64]
        rp = (rp + [0] * 64)[:64]
        eff = effects.get(step, [])
        blob += struct.pack("<II64I64II", step, h, *rq, *rp, len(eff))
        for addr, n, before, after in eff:
            pad = b"\0" * (-n % 4)
            blob += struct.pack("<QI", addr, n) + before + pad + after + pad
    open(out, "wb").write(blob)
    print("%d exchanges (%d with buffer effects), %d bytes -> %s"
          % (len(keep), sum(1 for s in keep if s in effects), len(blob), out))


if __name__ == "__main__":
    main()

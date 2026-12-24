#!/usr/bin/env python3
"""The driver's shader cache as one read-only file for the package (tools/driver_pc/make_driver_cache.sh).

  pack <cache folder> <out> [<foz>] <out>.foz and <out>_idx.foz from the files RADV wrote (mesa_shader_cache/xx/...),
                                    without what <foz> has
  list <out>.foz | <cache folder>   identity, entries, bytes
  compare <a> <b>                   entry by entry (either kind): one from a console (/data/FFRL00001/mesa-cache) against
                                    the packaged one proves on the console's own data that both compilers agree

An entry is Mesa's cache item: the driver's identity (cache version, driver id, GPU name, pointer size, flags), metadata,
crc32, size, and the zlib stream. Its name is the BLAKE3 hash of the identity and what was asked for; a database keeps 160 bits of it. The file
format is Fossilize's, as src/util/fossilize_db.c reads it."""
import os
import struct
import sys
import zlib

MAGIC = b"\x81FOSSILIZEDB\0\0\0\x06"


def crc32(b):   # (util_hash_crc32: zlib's, inverted)
    return ~zlib.crc32(b) & 0xffffffff


def folder(path):
    r = {}
    for d, _, names in os.walk(path):
        for n in names:
            key = os.path.basename(d) + n
            if len(key) == 64 and all(c in "0123456789abcdef" for c in key):
                with open(os.path.join(d, n), "rb") as f:
                    r[key[:40]] = f.read()
    return r


def foz(path):
    with open(path, "rb") as f:
        d = f.read()
    if d[:16] != MAGIC:
        raise SystemExit("%s: not a Fossilize database of version 6" % path)
    r, at = {}, 16
    while at < len(d):
        key = d[at:at + 40].decode()
        size, _, crc, _ = struct.unpack_from("<4I", d, at + 40)
        item = d[at + 56:at + 56 + size]
        if len(item) != size or crc32(item) != crc:
            raise SystemExit("%s: entry %s is damaged" % (path, key))
        r[key] = item
        at += 56 + size
    return r


def load(path):
    return folder(path) if os.path.isdir(path) else foz(path)


def split(item):
    """identity, contents (checked)"""
    at = 1
    for _ in range(2):
        at = item.index(b"\0", at) + 1
    at += 1 + 8
    ident = item[:at]
    kind, = struct.unpack_from("<I", item, at)
    if kind != 0:
        raise ValueError("metadata %d" % kind)
    crc, size = struct.unpack_from("<2I", item, at + 4)
    if crc32(item[at + 12:]) != crc:
        raise ValueError("crc")
    raw = zlib.decompress(item[at + 12:])
    if len(raw) != size:
        raise ValueError("size")
    return ident, raw


def name(ident):
    v, rest = ident[0], ident[1:]
    a, b, _ = rest.split(b"\0", 2)
    return "cache version %d, driver %s, %s, %d-bit" % (v, a.decode(), b.decode(), ident[-9] * 8)


def pack(src, out, first=None):
    have = foz(first) if first else {}
    items = {k: v for k, v in folder(src).items() if k not in have}
    if not items:
        raise SystemExit("no entries in %s" % src)
    idents = {split(v)[0] for v in items.values()}
    if len(idents) != 1:
        raise SystemExit("entries of %d drivers in %s" % (len(idents), src))
    db, idx = bytearray(MAGIC), bytearray(MAGIC)
    for key in sorted(items):
        v = items[key]
        db += key.encode()
        idx += key.encode() + struct.pack("<4IQ", 8, 1, 0, 8, len(db))
        db += struct.pack("<4I", len(v), 1, crc32(v), len(v)) + v
    for path, data in ((out + ".foz", db), (out + "_idx.foz", idx)):
        with open(path + ".tmp", "wb") as f:
            f.write(data)
        os.replace(path + ".tmp", path)
    if foz(out + ".foz") != items:
        raise SystemExit("written wrong")
    print("%d entries, %d bytes; %s" % (len(items), len(db) + len(idx), name(idents.pop())))


def main(a):
    if len(a) in (3, 4) and a[0] == "pack":
        return pack(*a[1:])
    if len(a) == 2 and a[0] == "list":
        s = {k: split(v) for k, v in load(a[1]).items()}
        for i in sorted({v[0] for v in s.values()}):
            m = [v[1] for v in s.values() if v[0] == i]
            print("%s: %d entries, %d bytes unpacked" % (name(i), len(m), sum(map(len, m))))
        return 0
    if len(a) == 3 and a[0] == "compare":
        x, y = ({k: split(v) for k, v in load(p).items()} for p in a[1:])
        both = x.keys() & y.keys()
        bad = sorted(k for k in both if x[k][1] != y[k][1])
        print("%d and %d entries, %d in both, %d of those with other contents" % (len(x), len(y), len(both), len(bad)))
        for i in sorted({v[0] for v in x.values()} ^ {v[0] for v in y.values()}):
            print("  only one side has:", name(i))
        for k in bad[:20]:
            print("  differs:", k, len(x[k][1]), len(y[k][1]))
        return 1 if bad or not both else 0
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

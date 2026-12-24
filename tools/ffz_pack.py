#!/usr/bin/env python3
"""Pack a big read-only file as FFZ1 (port/live/rt/ffz.h): independently compressed LZ4 blocks the live runtime
decodes on several threads while it reads the next ones. Used for /data/FFRL/game_full.so.ffz and
/data/FFRL/images/*.ffz on the PS4 (port/live/ps4/upload_manifest.sh), whose disk gives ~70 MB/s.

    python3 tools/ffz_pack.py SRC DST [--chunk KiB] [--level N] [--jobs N]
    python3 tools/ffz_pack.py --check DST SRC      (decode DST and compare it with SRC)

Every block is decoded again and compared before DST is written (atomically, through DST.tmp). Needs python3-lz4.
"""
import argparse
import hashlib
import multiprocessing
import os
import struct
import sys

import lz4.block

K_LZ4, K_STORED, K_ZERO = 0, 1, 2
HDR = struct.Struct('<4sIQII32s')   # magic, header bytes, raw size, chunk size, chunk count, sha256 of the raw file


def pack_one(args):
    data, level = args
    if data.count(0) == len(data):   # all zero
        return K_ZERO, b''
    c = lz4.block.compress(data, mode='high_compression', compression=level, store_size=False)
    if lz4.block.decompress(c, uncompressed_size=len(data)) != data:
        raise RuntimeError('lz4 round trip failed')
    if len(c) >= len(data) - len(data) // 32:
        return K_STORED, data
    return K_LZ4, c


def unpack(path):
    with open(path, 'rb') as f:
        magic, hdr, raw, chunk, count, sha = HDR.unpack(f.read(HDR.size))
        if magic != b'FFZ1':
            raise SystemExit(f'{path}: not FFZ1')
        table = [struct.unpack('<QII', f.read(16)) for _ in range(count)]
        out = bytearray()
        for i, (off, size, kind) in enumerate(table):
            n = min(chunk, raw - i * chunk)
            f.seek(off)
            d = f.read(size)
            if kind == K_ZERO:
                out += bytes(n)
            elif kind == K_STORED:
                out += d
            else:
                out += lz4.block.decompress(d, uncompressed_size=n)
        return bytes(out), sha


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('src')
    ap.add_argument('dst')
    ap.add_argument('--chunk', type=int, default=256, help='block size in KiB (default 256)')
    ap.add_argument('--level', type=int, default=9, help='LZ4 HC level (default 9)')
    ap.add_argument('--jobs', type=int, default=os.cpu_count())
    ap.add_argument('--check', action='store_true', help='decode src (an FFZ1 file) and compare it with dst')
    a = ap.parse_args()
    if a.check:
        data, sha = unpack(a.src)
        with open(a.dst, 'rb') as f:
            ref = f.read()
        ok = data == ref and hashlib.sha256(ref).digest() == sha
        print(f'{a.src}: {"matches" if ok else "DIFFERS FROM"} {a.dst} ({len(ref)} bytes)')
        sys.exit(0 if ok else 1)
    with open(a.src, 'rb') as f:
        raw = f.read()
    chunk = a.chunk << 10
    if chunk & (chunk - 1) or not 4096 <= chunk <= 16 << 20:
        raise SystemExit('--chunk: a power of two between 4 KiB and 16 MiB')
    pieces = [(raw[i:i + chunk], a.level) for i in range(0, len(raw), chunk)]
    with multiprocessing.Pool(a.jobs) as pool:
        blocks = pool.map(pack_one, pieces, chunksize=4)
    hdr = HDR.size + 16 * len(blocks)
    table, off = [], hdr
    for kind, d in blocks:
        table.append(struct.pack('<QII', off if d else 0, len(d), kind))
        off += len(d)
    tmp = a.dst + '.tmp'
    with open(tmp, 'wb') as f:
        f.write(HDR.pack(b'FFZ1', hdr, len(raw), chunk, len(blocks), hashlib.sha256(raw).digest()))
        f.write(b''.join(table))
        for _, d in blocks:
            f.write(d)
    data, _ = unpack(tmp)
    if data != raw:
        os.unlink(tmp)
        raise SystemExit(f'{a.dst}: decoded file differs from {a.src}')
    os.replace(tmp, a.dst)
    kinds = [k for k, _ in blocks]
    print(f'{a.dst}: {len(raw)} -> {off} bytes ({100.0 * off / max(len(raw), 1):.1f}%), {len(blocks)} blocks of '
          f'{a.chunk} KiB ({kinds.count(K_LZ4)} lz4, {kinds.count(K_STORED)} stored, {kinds.count(K_ZERO)} zero)')


if __name__ == '__main__':
    main()

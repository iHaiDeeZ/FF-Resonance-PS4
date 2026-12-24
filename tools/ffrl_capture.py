#!/usr/bin/env python3
"""FF Resonance frame captures (port/live/rt/diag/vk_diag.inc): read them on any PC, fetch them from the PS4.

A capture is a folder <data>/diag/capture_NNN/ (PS4: /data/FFRL00001/diag/capture_NNN) with README.txt, final.png,
passes/ (each render pass's targets), passes.txt, draws.txt and capture.ffcap (the replayable frame).

  python tools/ffrl_capture.py pull NNN [--to build/captures]      fetch capture_NNN from the PS4 (PS4_FTP=ftp://<ip>:2121)
  python tools/ffrl_capture.py pull --list                          the captures, profiles and hang.log on the PS4
  python tools/ffrl_capture.py info <capture folder>                header, chunks, sizes; checks the file is complete
  python tools/ffrl_capture.py final <capture folder> [out.png]     the final image out of capture.ffcap
  python tools/ffrl_capture.py images <capture folder> [--out dir] [--min 64]
                                                                    level 0 / layer 0 of every captured image as PNG
                                                                    (RGBA8, BGRA8, RGBA16F, R11G11B10F, RGB10A2, R8, RG8,
                                                                    R16F, R32F, D32, D16; HDR clamped to 0..1)
  python tools/ffrl_capture.py draws <capture folder>               what draws.txt says is suspicious: skipped draws,
                                                                    dummy binds, view mismatches, formats without a Vulkan
                                                                    format, logic op / alpha test not applied, hidden draws

The replay itself runs on Linux: bash tools/ffrl_capture_replay.sh <capture folder>.
Standard library only (zlib for PNG, ftplib for the PS4).
"""
import ftplib
import os
import struct
import sys
import zlib
from urllib.parse import urlparse

# ---------------------------------------------------------------------------------------------- the file


def lz4_block(src, raw):
    """Decodes one LZ4 block (the standard block format: dg_lz4 writes it) of `raw` bytes."""
    out = bytearray()
    i, n = 0, len(src)
    while i < n:
        tok = src[i]
        i += 1
        lit = tok >> 4
        if lit == 15:
            while True:
                b = src[i]
                i += 1
                lit += b
                if b != 255:
                    break
        out += src[i:i + lit]
        i += lit
        if i >= n:
            break
        off = src[i] | src[i + 1] << 8
        i += 2
        ml = tok & 15
        if ml == 15:
            while True:
                b = src[i]
                i += 1
                ml += b
                if b != 255:
                    break
        ml += 4
        start = len(out) - off
        if off <= 0 or start < 0:
            raise ValueError("bad LZ4 match offset")
        if off >= ml:
            out += out[start:start + ml]
        else:
            for k in range(ml):
                out.append(out[start + k])
    if len(out) != raw:
        raise ValueError("LZ4 block: %d bytes, expected %d" % (len(out), raw))
    return bytes(out)


HDR = struct.Struct("<8sII" + "I" * 8 + "IIII" + "QQ" + "64s")
HDR_NAMES = ("magic", "hsize", "version", "sz_S", "sz_tex", "sz_view", "sz_samp", "sz_treg", "sz_desc", "sz_setrt",
             "op_count", "origin_upper_left", "astc_native", "d24_native", "placed", "frame", "time_ms", "build")


class Capture:
    def __init__(self, folder):
        self.folder = folder
        path = os.path.join(folder, "capture.ffcap") if os.path.isdir(folder) else folder
        self.path = path
        self.f = open(path, "rb")
        h = self.f.read(HDR.size)
        if len(h) < HDR.size or h[:8] != b"FFCAP001":
            raise SystemExit("%s: not a capture (no FFCAP001 header)" % path)
        self.h = dict(zip(HDR_NAMES, HDR.unpack(h)))
        self.h["build"] = self.h["build"].split(b"\0")[0].decode(errors="replace")
        self.f.seek(self.h["hsize"])

    def chunks(self, load=None):
        """(tag, flags, raw size, stored size, data or None) for each chunk; data for the tags in `load`."""
        self.f.seek(self.h["hsize"])
        while True:
            hd = self.f.read(24)
            if len(hd) < 24:
                return
            tag, flags, raw, stored = struct.unpack("<4sIQQ", hd)
            tag = tag.decode(errors="replace")
            at = self.f.tell()
            data = None
            if load is not None and tag in load:
                data = self._data(flags, raw, stored)
            self.f.seek(at + stored)
            yield tag, flags, raw, stored, data

    def _data(self, flags, raw, stored):
        if not flags & 1:
            return self.f.read(raw)
        out, end = [], self.f.tell() + stored
        while self.f.tell() < end:
            k, c = struct.unpack("<II", self.f.read(8))
            b = self.f.read(c)
            out.append(b if c == k else lz4_block(b, k))
        return b"".join(out)


# ---------------------------------------------------------------------------------------------- PNG


def png_write(path, w, h, rgba):
    rows = b"".join(b"\0" + rgba[y * w * 4:(y + 1) * w * 4] for y in range(h))
    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(rows, 6)) + chunk(b"IEND", b""))


def half(u):
    s, e, m = u >> 15, (u >> 10) & 31, u & 1023
    v = (m / 1024.0) * 2.0 ** -14 if e == 0 else float("inf") if e == 31 else (1 + m / 1024.0) * 2.0 ** (e - 15)
    return -v if s else v


def u8(x):
    return 0 if x != x or x <= 0 else 255 if x >= 1 else int(x * 255 + 0.5)


def uf11(u, mb):   # unsigned float (R11G11B10F): 5-bit exponent, mb-bit mantissa
    e, m = u >> mb, u & ((1 << mb) - 1)
    if e == 0:
        return (m / float(1 << mb)) * 2.0 ** -14
    return (1 + m / float(1 << mb)) * 2.0 ** (e - 15)


# VkFormat values
VKF = {37: "R8G8B8A8_UNORM", 43: "R8G8B8A8_SRGB", 44: "B8G8R8A8_UNORM", 50: "B8G8R8A8_SRGB", 9: "R8_UNORM",
       16: "R8G8_UNORM", 97: "R16G16B16A16_SFLOAT", 122: "B10G11R11_UFLOAT", 64: "A2B10G10R10_UNORM",
       76: "R16_SFLOAT", 100: "R32_SFLOAT", 126: "D32_SFLOAT", 124: "D16_UNORM", 130: "D32_SFLOAT_S8_UINT",
       83: "R16G16_SFLOAT", 103: "R32G32_SFLOAT", 109: "R32G32B32A32_SFLOAT"}


def to_rgba8(fmt, w, h, b):
    n = w * h
    out = bytearray(n * 4)
    if fmt in (37, 43):
        out[:] = b[:n * 4]
    elif fmt in (44, 50):
        for i in range(n):
            out[4 * i:4 * i + 4] = bytes((b[4 * i + 2], b[4 * i + 1], b[4 * i], b[4 * i + 3]))
    elif fmt == 9:
        for i in range(n):
            out[4 * i:4 * i + 4] = bytes((b[i], b[i], b[i], 255))
    elif fmt == 16:
        for i in range(n):
            out[4 * i:4 * i + 4] = bytes((b[2 * i], b[2 * i + 1], 0, 255))
    elif fmt == 97:
        v = struct.unpack("<%dH" % (n * 4), b[:n * 8])
        for i in range(n):
            out[4 * i:4 * i + 4] = bytes(u8(half(v[4 * i + k])) for k in range(4))
    elif fmt == 83:
        v = struct.unpack("<%dH" % (n * 2), b[:n * 4])
        for i in range(n):
            out[4 * i:4 * i + 4] = bytes((u8(half(v[2 * i])), u8(half(v[2 * i + 1])), 0, 255))
    elif fmt == 109:
        v = struct.unpack("<%df" % (n * 4), b[:n * 16])
        for i in range(n):
            out[4 * i:4 * i + 4] = bytes(u8(v[4 * i + k]) for k in range(4))
    elif fmt == 103:
        v = struct.unpack("<%df" % (n * 2), b[:n * 8])
        for i in range(n):
            out[4 * i:4 * i + 4] = bytes((u8(v[2 * i]), u8(v[2 * i + 1]), 0, 255))
    elif fmt == 122:
        v = struct.unpack("<%dI" % n, b[:n * 4])
        for i in range(n):
            x = v[i]
            out[4 * i:4 * i + 4] = bytes((u8(uf11(x & 0x7ff, 6)), u8(uf11(x >> 11 & 0x7ff, 6)), u8(uf11(x >> 22, 5)), 255))
    elif fmt == 64:
        v = struct.unpack("<%dI" % n, b[:n * 4])
        for i in range(n):
            x = v[i]
            out[4 * i:4 * i + 4] = bytes(((x & 1023) >> 2, (x >> 10 & 1023) >> 2, (x >> 20 & 1023) >> 2, (x >> 30) * 85))
    elif fmt in (76,):
        v = struct.unpack("<%dH" % n, b[:n * 2])
        for i in range(n):
            g = u8(half(v[i]))
            out[4 * i:4 * i + 4] = bytes((g, g, g, 255))
    elif fmt in (100, 126, 130):
        v = struct.unpack("<%df" % n, b[:n * 4])
        lo, hi = min(v), max(v)
        span = (hi - lo) or 1.0
        for i in range(n):
            g = u8((v[i] - lo) / span)
            out[4 * i:4 * i + 4] = bytes((g, g, g, 255))
    elif fmt == 124:
        v = struct.unpack("<%dH" % n, b[:n * 2])
        for i in range(n):
            g = v[i] >> 8
            out[4 * i:4 * i + 4] = bytes((g, g, g, 255))
    else:
        return None
    return bytes(out)


# ---------------------------------------------------------------------------------------------- commands


def cmd_info(folder):
    c = Capture(folder)
    h = c.h
    print("%s\n  build %s, version %d, frame %d at %.1f s" % (c.path, h["build"], h["version"], h["frame"], h["time_ms"] / 1e3))
    print("  origin upper-left %d, ASTC native %d, D24 native %d, placed pools %d" %
          (h["origin_upper_left"], h["astc_native"], h["d24_native"], h["placed"]))
    print("  struct sizes: state %d, tex_t %d, view_t %d, sampler %d, registration %d, texdesc %d, set_rt %d; %d record ops" %
          (h["sz_S"], h["sz_tex"], h["sz_view"], h["sz_samp"], h["sz_treg"], h["sz_desc"], h["sz_setrt"], h["op_count"]))
    tags, order, end, final = {}, [], False, None
    for tag, flags, raw, stored, data in c.chunks(load={"FIMG", "PAGE"}):
        t = tags.setdefault(tag, [0, 0, 0, 0])
        t[0] += 1
        t[1] += raw
        t[2] += stored
        if tag == "PAGE" and data:
            t[3] += struct.unpack_from("<I", data, 4)[0]
        if tag == "FIMG" and data:
            final = struct.unpack_from("<II", data)
        if tag not in order:
            order.append(tag)
        end |= tag == "END "
    names = {"POOL": "GPU pools", "TREG": "texture registrations", "SREG": "sampler registrations", "STAT": "replay state",
             "TEXT": "texture table", "IMAG": "images at the frame start", "PAGE": "guest memory pages",
             "SUBM": "submissions (NVN records)", "RELS": "texture releases", "FIMG": "final image", "FRAM": "presented",
             "END ": "end"}
    print("  %-5s %6s %10s %10s  %s" % ("chunk", "count", "raw MiB", "file MiB", ""))
    for tag in order:
        n, raw, stored, pages = tags[tag]
        extra = " (%d pages of 4 KiB)" % pages if tag == "PAGE" else ""
        print("  %-5s %6d %10.1f %10.1f  %s%s" % (tag, n, raw / 1048576.0, stored / 1048576.0, names.get(tag, ""), extra))
    size = os.path.getsize(c.path)
    print("  %.1f MiB on disk%s%s" % (size / 1048576.0, ", final image %dx%d" % final if final else "",
                                       "" if end else "; NO END CHUNK: the capture was cut short"))


def cmd_final(folder, out=None):
    c = Capture(folder)
    for tag, flags, raw, stored, data in c.chunks(load={"FIMG"}):
        if tag == "FIMG":
            w, h = struct.unpack_from("<II", data)
            out = out or os.path.join(os.path.dirname(c.path), "final_from_ffcap.png")
            png_write(out, w, h, data[8:8 + w * h * 4])
            print("%s: %dx%d" % (out, w, h))
            return
    raise SystemExit("no final image in %s" % c.path)


def cmd_images(folder, outdir=None, minsize=64):
    c = Capture(folder)
    sd = c.h["sz_desc"]
    outdir = outdir or os.path.join(os.path.dirname(c.path), "images")
    os.makedirs(outdir, exist_ok=True)
    n = skipped = compressed = 0
    for tag, flags, raw, stored, data in c.chunks(load={"IMAG"}):
        if tag != "IMAG":
            continue
        addr = struct.unpack_from("<Q", data)[0]
        p = 8 + sd
        vk, w, h, d3, lv, ly, asp, smp, td, ts, blk = struct.unpack_from("<i10I", data, p)
        p += 44
        p = (p + 7) & ~7
        nbytes = struct.unpack_from("<Q", data, p)[0]
        p += 8
        if w < minsize and h < minsize:
            skipped += 1
            continue
        if not td:
            continue
        if blk:   # block-compressed (BCn / ETC2 / ASTC blocks of blk & 0xff by blk >> 8 texels): kept for the replay only
            compressed += 1
            continue
        img = to_rgba8(vk, w, h, data[p:p + w * h * d3 * td])
        name = "img_%x_%dx%d_%s.png" % (addr, w, h, VKF.get(vk, "vk%d" % vk))
        if img is None:
            print("  %s: format %s not converted" % (name, VKF.get(vk, vk)))
            continue
        png_write(os.path.join(outdir, name), w, h, img)
        n += 1
    print("%d images written to %s (%d smaller than %d px left out, %d block-compressed not converted)"
          % (n, outdir, skipped, minsize, compressed))


def cmd_draws(folder):
    path = os.path.join(folder, "draws.txt")
    lines = open(path, encoding="utf-8", errors="replace").read().splitlines()
    draw, cur = 0, None
    issues = {}
    shaders = {}
    for ln in lines:
        if ln.startswith("p") and " d" in ln[:12]:
            cur = ln
            draw += 1
            parts = ln.split()
            fs = parts[parts.index("fs") + 1] if "fs" in parts else "-"
            shaders[fs] = shaders.get(fs, 0) + 1
            if "SKIPPED" in ln:
                issues.setdefault("skipped draws", []).append(ln)
            if "HIDDEN" in ln:
                issues.setdefault("hidden by the draw inspector", []).append(ln)
            if "not applied" in ln:
                issues.setdefault("state not applied (logic op / alpha test)", []).append(ln)
            continue
        for key, what in (("dummy", "dummy binds (texture reads 0)"), ("VIEW TYPE MISMATCH", "view type mismatches"),
                          ("NO VULKAN FORMAT", "formats without a Vulkan format"), ("ASTC", "ASTC textures"),
                          ("no image yet", "textures without an image at the draw (made at the bind)")):
            if key in ln:
                issues.setdefault(what, []).append((cur or "?")[:60] + "  <- " + ln.strip())
    print("%s: %d draws, %d fragment shaders" % (path, draw, len(shaders)))
    for what, l in issues.items():
        print("\n== %s: %d" % (what, len(l)))
        for x in l[:25]:
            print("  " + x)
        if len(l) > 25:
            print("  ... %d more" % (len(l) - 25))


# ---------------------------------------------------------------------------------------------- the PS4


def ftp_connect():
    url = os.environ.get("PS4_FTP")
    if not url:
        raise SystemExit("set PS4_FTP=ftp://<console ip>:2121 (the PS4's FTP server, e.g. GoldHEN's)")
    u = urlparse(url)
    ftp = ftplib.FTP()
    ftp.connect(u.hostname, u.port or 21, timeout=30)
    ftp.login(u.username or "anonymous", u.password or "")
    return ftp


def ftp_list(ftp, path):
    try:
        return sorted(x for x in ftp.nlst(path) if not x.endswith("/.") and not x.endswith("/.."))
    except ftplib.error_perm:
        return []


def ftp_get_tree(ftp, src, dst):
    os.makedirs(dst, exist_ok=True)
    total = 0
    for p in ftp_list(ftp, src):
        name = p.rstrip("/").split("/")[-1]
        if name in (".", ".."):
            continue
        full = p if p.startswith("/") else src.rstrip("/") + "/" + name
        try:
            ftp.cwd(full)
            ftp.cwd("/")
            total += ftp_get_tree(ftp, full, os.path.join(dst, name))
            continue
        except ftplib.error_perm:
            pass
        with open(os.path.join(dst, name), "wb") as f:
            ftp.retrbinary("RETR " + full, f.write)
        total += os.path.getsize(os.path.join(dst, name))
        print("  %s (%.1f MiB)" % (full, os.path.getsize(os.path.join(dst, name)) / 1048576.0))
    return total


def cmd_pull(args):
    ftp = ftp_connect()
    data = "/data/FFRL00001"
    if "--list" in args:
        for d in ("diag", "profiles"):
            for p in ftp_list(ftp, data + "/" + d):
                print(p)
        for f in ("hang.log", "live.log", "crash.log"):
            print(data + "/" + f)
        return
    to = "build/captures"
    if "--to" in args:
        to = args[args.index("--to") + 1]
    what = [a for a in args if not a.startswith("--") and a != to]
    if not what:
        raise SystemExit("which capture? (a number, or --list)")
    for w in what:
        if w in ("hang.log", "live.log", "crash.log") or w.startswith("profile"):
            src = data + ("/profiles/" + w if w.startswith("profile") else "/" + w)
            os.makedirs(to, exist_ok=True)
            with open(os.path.join(to, os.path.basename(src)), "wb") as f:
                ftp.retrbinary("RETR " + src, f.write)
            print(os.path.join(to, os.path.basename(src)))
            continue
        name = "capture_%03d" % int(w)
        n = ftp_get_tree(ftp, data + "/diag/" + name, os.path.join(to, name))
        print("%s: %.1f MiB" % (os.path.join(to, name), n / 1048576.0))


def main(argv):
    if len(argv) < 2 or argv[1] in ("-h", "--help"):
        print(__doc__)
        return
    cmd, a = argv[1], argv[2:]
    if cmd == "info":
        cmd_info(a[0])
    elif cmd == "final":
        cmd_final(a[0], a[1] if len(a) > 1 else None)
    elif cmd == "images":
        out = a[a.index("--out") + 1] if "--out" in a else None
        mn = int(a[a.index("--min") + 1]) if "--min" in a else 64
        cmd_images(a[0], out, mn)
    elif cmd == "draws":
        cmd_draws(a[0])
    elif cmd == "pull":
        cmd_pull(a)
    else:
        raise SystemExit("unknown command %s (see --help)" % cmd)


if __name__ == "__main__":
    main(sys.argv)

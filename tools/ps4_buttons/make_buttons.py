#!/usr/bin/env python3
"""PlayStation 4 buttons for the game's button pictures, drawn with PromptFont (SIL Open Font License 1.1,
PROMPTFONT-LICENSE.txt beside this file).

The game shows its buttons with small textures (/Game/UI/Textures/KeyHelp: the Switch set, and a few pictures shared by
all gamepads). This draws a PS4 button for each one the Switch build uses and writes them as finished packages: the
original package of your own dump with other pixels in it, nothing else changed. The runtime serves them in place
of the originals while the game reads its container (port/live/rt/buttons.c); the game's files stay as they are.
The names follow the pad mapping of port/live/rt/host_input_ps4.c. Confirm (A) and back (B) are made twice: Cross or
Circle confirms, a setting of the console.

    python tools/ps4_buttons/make_buttons.py [--out build/ffrl_buttons.bin] [--preview picture.png] [--title <dump>]

The file (little endian): "FFBT", u32 version 1, u64 bytes of the .ucas and of the .utoc it was made for, u32 pictures,
u32 0; per picture u64 where its block entry stands in the .utoc, the 12 bytes there, u32 0 always / 1 only when Cross
confirms / 2 only when Circle confirms, u32 offset of its package in this file (a multiple of 16), u32 bytes, u64 0; the
packages. Needs Pillow and unicorn (tools/ffrs_archive.py: the originals are Oodle streams).
"""
import argparse
import os
import struct
import sys

from PIL import Image, ImageDraw, ImageFilter, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import ffrs_archive   # noqa: E402

FONT = os.path.join(HERE, "promptfont.ttf")
SS = 16                                                     # drawing scale, for smooth edges
WHITE, DARK, RIM = (255, 255, 255), (22, 24, 30), (236, 239, 243)
CROSS, CIRCLE, SQUARE, TRIANGLE = (138, 184, 240), (255, 108, 108), (240, 142, 222), (72, 226, 164)
DIR = "FFRS/Content/UI/Textures/KeyHelp/"

# ---------------------------------------------------------------- drawing (a picture of w x h, SS times as large)


def font(size):
    return ImageFont.truetype(FONT, size)


def glyph(text, w, h):
    """The text as large as fits into w x h, centred, as a mask"""
    l, t, r, b = font(400).getbbox(text)
    f = font(max(1, int(400 * min(w / (r - l), h / (b - t)))))
    l, t, r, b = f.getbbox(text)
    m = Image.new("L", (int(w), int(h)), 0)
    ImageDraw.Draw(m).text(((w - (r - l)) / 2 - l, (h - (b - t)) / 2 - t), text, font=f, fill=255)
    return m


class Pic:
    def __init__(self, w=32, h=32):
        self.w, self.h = w, h
        self.im = Image.new("RGBA", (w * SS, h * SS), (0, 0, 0, 0))

    def put(self, mask, x, y, colour):                      # x, y in pixels of the finished picture
        self.im.paste(Image.new("RGBA", mask.size, colour + (255,)), (round(x * SS), round(y * SS)), mask)

    def shape(self, draw, colour):
        m = Image.new("L", self.im.size, 0)
        draw(ImageDraw.Draw(m))
        self.im.paste(Image.new("RGBA", m.size, colour + (255,)), (0, 0), m)

    def text(self, text, box, colour, stretch=False):
        x0, y0, x1, y1 = box
        m = glyph(text, (x1 - x0) * SS, (y1 - y0) * SS)
        self.put(m.crop(m.getbbox()).resize(m.size, Image.LANCZOS) if stretch else m, x0, y0, colour)

    def edge(self, px=0.75):                                # a thin dark edge, to read on light pictures too
        a = self.im.split()[3]
        wide = a.filter(ImageFilter.MaxFilter(2 * int(px * SS) + 1)).filter(ImageFilter.GaussianBlur(SS * 0.15))
        under = Image.new("RGBA", self.im.size, DARK + (255,))
        under.putalpha(wide)
        under.alpha_composite(self.im)
        self.im = under
        return self

    def done(self):
        # shrunk with the colours weighted by their opacity, so that no dark or light fringe appears
        im = self.im.convert("RGBa").resize((self.w, self.h), Image.BOX).convert("RGBA")
        return im


def disc(d, cx, cy, r, fill=255):
    d.ellipse(((cx - r) * SS, (cy - r) * SS, (cx + r) * SS, (cy + r) * SS), fill=fill)


def face(code, colour):
    """A face button: a dark disc with a light rim, the sign in its colour. PromptFont has a disc with the sign cut
    out: the sign is what the disc covers and the glyph does not."""
    p = Pic()
    p.shape(lambda d: disc(d, 16, 16, 15.9), RIM)
    p.shape(lambda d: disc(d, 16, 16, 13.7), DARK)
    size = 40 * SS
    m = glyph(chr(code), size, size)
    full = Image.new("L", m.size, 0)
    ImageDraw.Draw(full).ellipse((size * 0.17, size * 0.17, size * 0.83, size * 0.83), fill=255)
    sign = Image.composite(m.point(lambda v: 255 - v), Image.new("L", m.size, 0), full)
    sign = sign.filter(ImageFilter.MaxFilter(2 * int(0.45 * SS) + 1))   # (a little bolder: it is seen at 24 to 36 pixels)
    p.put(sign, -4, -4, colour)
    return p.done()


def shoulder(text, trigger):
    p = Pic()
    if trigger:                                             # L2, R2: straight top, round bottom
        p.shape(lambda d: (d.rounded_rectangle((1 * SS, 1 * SS, 31 * SS - 1, 31 * SS - 1), radius=11 * SS, fill=255),
                           d.rounded_rectangle((1 * SS, 1 * SS, 31 * SS - 1, 20 * SS), radius=3 * SS, fill=255)), WHITE)
        p.text(text, (4.5, 8, 27.5, 22), DARK)
    else:                                                   # L1, R1: a flat bar
        p.shape(lambda d: d.rounded_rectangle((1 * SS, 5 * SS, 31 * SS - 1, 27 * SS - 1), radius=5 * SS, fill=255), WHITE)
        p.text(text, (4.5, 9, 27.5, 23), DARK)
    return p.edge().done()


def plain(code, w=32, h=32, pad=1.0):
    p = Pic(w, h)
    p.text(chr(code), (pad, pad, w - pad, h - pad), WHITE)
    return p.edge().done()


def options():
    p = Pic()
    p.text("OPTIONS", (0.5, 1.0, 31.5, 9.5), WHITE, True)
    p.shape(lambda d: d.rounded_rectangle((11.5 * SS, 12 * SS, 20.5 * SS, 31 * SS - 1), radius=4.5 * SS, fill=255), WHITE)
    return p.edge().done()


def touchpad():
    p = Pic()
    p.shape(lambda d: d.rounded_rectangle((1 * SS, 5 * SS, 31 * SS - 1, 28 * SS - 1), radius=4 * SS, fill=255), WHITE)
    p.shape(lambda d: d.rectangle((3.6 * SS, 9 * SS, 28.4 * SS, 10.6 * SS), fill=255), DARK)
    p.text(chr(0x2193), (10.5, 12.2, 21.5, 26), DARK)
    return p.edge().done()


def stick_press(letter):
    p = Pic()
    ring(p, 16, 20, 11, letter)
    p.edge()
    q = Pic()
    q.text(chr(0x2193), (9, 0.8, 23, 12.6), WHITE)
    q.edge(1.2)
    p.im.alpha_composite(q.im)
    return p.done()


def ring(p, cx, cy, r, letter):
    p.shape(lambda d: disc(d, cx, cy, r), WHITE)
    p.shape(lambda d: disc(d, cx, cy, r - 1.6), DARK)
    p.shape(lambda d: disc(d, cx, cy, r - 3.1), WHITE)
    k = r * 0.46
    p.text(letter, (cx - k, cy - k, cx + k, cy + k), DARK)


def stick(letter):
    p = Pic()
    ring(p, 16, 16, 15, letter)
    return p.edge().done()


def stick_way(letter, ways):
    """The stick with an arrow for each way it is moved"""
    p = Pic()
    both_h, both_v = "l" in ways and "r" in ways, "u" in ways and "d" in ways
    n = 6.6                                                 # room of an arrow
    x0, x1 = (n if "l" in ways else 0.8), 32 - (n if "r" in ways else 0.8)
    y0, y1 = (n if "u" in ways else 0.8), 32 - (n if "d" in ways else 0.8)
    r = min(x1 - x0, y1 - y0) / 2
    cx = 16 if both_h or not set(ways) & set("lr") else (x0 + r if "l" in ways else x1 - r)
    cy = 16 if both_v or not set(ways) & set("ud") else (y0 + r if "u" in ways else y1 - r)
    ring(p, cx, cy, r, letter)
    t, s = 5.2, 6.4                                         # an arrow's length and half its width
    tri = {"l": [(0.8, cy), (0.8 + t, cy - s), (0.8 + t, cy + s)], "r": [(31.2, cy), (31.2 - t, cy - s), (31.2 - t, cy + s)],
           "u": [(cx, 0.8), (cx - s, 0.8 + t), (cx + s, 0.8 + t)], "d": [(cx, 31.2), (cx - s, 31.2 - t), (cx + s, 31.2 - t)]}
    for w in ways:
        p.shape(lambda d, w=w: d.polygon([(x * SS, y * SS) for x, y in tri[w]], fill=255), WHITE)
    return p.edge(0.6).done()


def dpad(code, w=32, h=32):
    return plain(code, w, h, 0.9)


def controller(w, h):
    p = Pic(w, h)
    p.text(chr(0x243C), (3, 10, w - 3, h - 10), WHITE)
    return p.edge(1.0).done()


A_CROSS, A_CIRCLE = lambda: face(0x21E3, CROSS), lambda: face(0x21E2, CIRCLE)
# package -> (when, picture) as in the head of this file
PICTURES = {
    "Key_SW/Key_Switch_A": [(1, A_CROSS), (2, A_CIRCLE)],
    "Key_SW/Key_Switch_B": [(1, A_CIRCLE), (2, A_CROSS)],
    "Key_SW/Key_Switch_X": lambda: face(0x21E1, TRIANGLE),
    "Key_SW/Key_Switch_Y": lambda: face(0x21E0, SQUARE),
    "Key_SW/Key_Switch_L": lambda: shoulder("L1", 0),
    "Key_SW/Key_Switch_R": lambda: shoulder("R1", 0),
    "Key_SW/Key_Switch_ZL": lambda: shoulder("L2", 1),
    "Key_SW/Key_Switch_ZR": lambda: shoulder("R2", 1),
    "Key_SW/Key_Switch_PLUS": options,
    "Key_SW/Key_Switch_MINUS": touchpad,
    "Key_SW/Key_Switch_UP": lambda: dpad(0x219F),
    "Key_SW/Key_Switch_DOWN": lambda: dpad(0x21A1),
    "Key_SW/Key_Switch_LEFT": lambda: dpad(0x219E),
    "Key_SW/Key_Switch_RIGHT": lambda: dpad(0x21A0),
    "Key_SW/Key_Switch_LStick": lambda: stick("L"),
    "Key_SW/Key_Switch_RStick": lambda: stick("R"),
    "Key_SW/Key_Switch_LStick_LeftRight": lambda: stick_way("L", "lr"),
    "Key_SW/Key_Switch_RStick_LeftRight": lambda: stick_way("R", "lr"),
    "Key_SW/Key_Switch_LStick_UpDown": lambda: stick_way("L", "ud"),
    "Key_SW/Key_Switch_RStick_UpDown": lambda: stick_way("R", "ud"),
    "Key_SW/Key_Switch_LStick_Push": lambda: stick_press("L"),
    "Key_SW/Key_Switch_RStick_Push": lambda: stick_press("R"),
    # shared by all gamepads; the Switch build uses these of them
    "Key_WIN/KEY_WINpad_STICK_L_UP": lambda: stick_way("L", "u"),
    "Key_WIN/KEY_WINpad_STICK_L_DOWN": lambda: stick_way("L", "d"),
    "Key_WIN/KEY_WINpad_STICK_L_LEFT": lambda: stick_way("L", "l"),
    "Key_WIN/KEY_WINpad_STICK_L_RIGHT": lambda: stick_way("L", "r"),
    "Key_WIN/KEY_WINpad_STICK_R_UP": lambda: stick_way("R", "u"),
    "Key_WIN/KEY_WINpad_STICK_R_DOWN": lambda: stick_way("R", "d"),
    "Key_WIN/KEY_WINpad_STICK_R_LEFT": lambda: stick_way("R", "l"),
    "Key_WIN/KEY_WINpad_STICK_R_RIGHT": lambda: stick_way("R", "r"),
    "Key_WIN/KEY_WINpad_CROSSKEY": lambda: dpad(0x21CE),
    "Key_WIN/KEY_WINpad_CROSSKEY_UPDOWN": lambda: dpad(0x21A3),
    "Key_WIN/KEY_WINpad_CROSSKEY_RIGHTLEFT": lambda: dpad(0x21A2),
    "Key_SW/T_Options_Gamepad_Switch": lambda: controller(64, 64),
}


# ---------------------------------------------------------------- DXT5 (BC3)
def _565(c):
    r, g, b = (max(0, min(255, round(v))) for v in c)
    return (r * 31 + 127) // 255 << 11 | (g * 63 + 127) // 255 << 5 | (b * 31 + 127) // 255


def _888(v):
    r, g, b = v >> 11, v >> 5 & 63, v & 31
    return r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2


def _alpha(a):
    """8 bytes: the better of the two modes (8 steps, or 6 steps with exact 0 and 255)"""
    best = None
    inner = [v for v in a if 0 < v < 255]
    ends = [(max(a), min(a))]
    if inner:
        ends.append((min(inner), max(inner)))
    for a0, a1 in ends:
        if a0 > a1:
            t = [a0, a1] + [((7 - i) * a0 + i * a1) / 7 for i in range(1, 7)]
        else:
            t = [a0, a1] + [((5 - i) * a0 + i * a1) / 5 for i in range(1, 5)] + [0, 255]
        idx = [min(range(8), key=lambda k, v=v: abs(t[k] - v)) for v in a]
        err = sum((t[k] - v) ** 2 for k, v in zip(idx, a))
        if best is None or err < best[0]:
            best = err, bytes((a0, a1)) + sum(k << 3 * i for i, k in enumerate(idx)).to_bytes(6, "little")
    return best[1]


def _colour(px):
    """8 bytes, four-colour mode; pixels count by their opacity"""
    seen = [p for p in px if p[3] > 0] or px
    cand = list({_565(p[:3]) for p in seen})
    best = None
    if len(cand) == 1:
        pairs = [(cand[0], cand[0])]
    else:
        pairs = [(x, y) for i, x in enumerate(cand) for y in cand[:i]]
    for x, y in pairs:
        x, y = max(x, y), min(x, y)
        c0, c1 = _888(x), _888(y)
        t = [c0, c1, tuple((2 * u + v) / 3 for u, v in zip(c0, c1)), tuple((u + 2 * v) / 3 for u, v in zip(c0, c1))]
        if x == y:
            t = [c0]
        err, idx = 0, []
        for p in px:
            e = [sum((u - v) ** 2 for u, v in zip(q, p)) for q in t]
            k = e.index(min(e))
            err += e[k] * (p[3] + 1)
            idx.append(k)
        if best is None or err < best[0]:
            best = err, struct.pack("<HHI", x, y, sum(k << 2 * i for i, k in enumerate(idx)))
    return best[1]


def dxt5(im):
    out = []
    for y in range(0, im.height, 4):
        for x in range(0, im.width, 4):
            px = [im.getpixel((x + i % 4, y + i // 4)) for i in range(16)]
            out.append(_alpha([p[3] for p in px]) + _colour(px))
    return b"".join(out)


def bleed(im):
    """Transparent pixels take the colour of their neighbours: the game's filter mixes them in at the edges"""
    px = {(x, y): im.getpixel((x, y)) for y in range(im.height) for x in range(im.width)}
    known = {k for k, v in px.items() if v[3]}
    while known and len(known) < len(px):
        new = {}
        for (x, y) in px.keys() - known:
            n = [px[q] for q in ((x - 1, y), (x + 1, y), (x, y - 1), (x, y + 1)) if q in known]
            if n:
                new[x, y] = tuple(sum(v[i] for v in n) // len(n) for i in range(3)) + (0,)
        px.update(new)
        known |= new.keys()
    out = Image.new("RGBA", im.size)
    for k, v in px.items():
        out.putpixel(k, v)
    return out


# ---------------------------------------------------------------- the game's packages
def texture(b):
    """(width, height, format, offset of the pixels) of a cooked texture package with one mip"""
    i = b.rfind(b"PF_")
    w, h, _, n = struct.unpack_from("<4I", b, i - 16)
    fmt = b[i:i + n - 1].decode()
    first, mips = struct.unpack_from("<2I", b, i + n)
    at = i + n + 12
    size = w * h * 4 if fmt == "PF_B8G8R8A8" else (w + 3) // 4 * ((h + 3) // 4) * 16
    if fmt not in ("PF_B8G8R8A8", "PF_DXT5") or first or mips != 1 or at + size + 28 != len(b) or \
            struct.unpack_from("<2I", b, at + size) != (w, h):
        raise ValueError(f"not the expected texture: {w}x{h} {fmt}, {mips} mips, {len(b)} bytes")
    return w, h, fmt, at, size


def pixels(im, w, h, fmt):
    if im.size != (w, h):
        im = im.convert("RGBa").resize((w, h), Image.LANCZOS).convert("RGBA")
    im = bleed(im)
    return dxt5(im) if fmt == "PF_DXT5" else im.tobytes("raw", "BGRA")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--out", default=os.path.join(ffrs_archive.ROOT, "build", "ffrl_buttons.bin"))
    ap.add_argument("--preview")
    ap.add_argument("--title", help="the extracted dump (default: input/extracted/...)")
    a = ap.parse_args()
    arc = ffrs_archive.Archive(a.title)
    files = arc.files()
    head = open(arc.base + ".utoc", "rb").read(148)
    toc, n = struct.unpack_from("<II", head, 20)
    phs, plain_, = struct.unpack_from("<I", head, 84)[0], struct.unpack_from("<I", head, 96)[0]
    table = toc + 22 * n + 4 * phs + 4 * plain_
    with open(arc.base + ".utoc", "rb") as f:
        utoc = f.read()
    entries, data, shown = [], b"", []
    first = 32 + 40 * sum(len(v) if isinstance(v, list) else 1 for v in PICTURES.values())
    first = (first + 15) & ~15
    for name, what in PICTURES.items():
        path = DIR + name + ".uasset"
        if path not in files:
            raise SystemExit(f"{path} is not in the container")
        i = files[path]
        off, size = arc.spans[i]
        block = off // arc.block
        if off % arc.block or size > arc.block:
            raise SystemExit(f"{path}: not one block of its own")
        at = table + 12 * block
        old = utoc[at:at + 12]
        chunk = arc.chunk(i)
        w, h, fmt, px, bytes_ = texture(chunk)
        for when, make in what if isinstance(what, list) else [(0, what)]:
            im = make()
            new = chunk[:px] + pixels(im, w, h, fmt) + chunk[px + bytes_:]
            assert len(new) == len(chunk) == size
            entries.append(struct.pack("<Q12s3I8x", at, old, when, first + len(data), size))
            data += new + bytes(-len(new) % 16)
            shown.append((name.split("/")[-1], new))
    out = struct.pack("<4sIQQII", b"FFBT", 1, os.path.getsize(arc.base + ".ucas"), len(utoc), len(entries), 0) + b"".join(entries)
    out += bytes(first - len(out)) + data
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    with open(a.out, "wb") as f:
        f.write(out)
    print(f"{a.out}: {len(entries)} pictures, {len(out)} bytes")
    if a.preview:
        preview(shown, a.preview)


def decode(b):
    """The picture in a finished package, as the game will show it"""
    w, h, fmt, at, size = texture(b)
    if fmt == "PF_B8G8R8A8":
        return Image.frombytes("RGBA", (w, h), b[at:at + size], "raw", "BGRA")
    return Image.frombytes("RGBA", (w, h), b[at:at + size], "bcn", 3)


def preview(shown, path):
    cols = 9
    big = Image.new("RGBA", (cols * 140, (len(shown) + cols - 1) // cols * 176), (52, 66, 96, 255))
    d = ImageDraw.Draw(big)
    for k, (name, b) in enumerate(shown):
        x, y = k % cols * 140 + 6, k // cols * 176 + 6
        im = decode(b)
        d.rectangle((x + 64, y + 100, x + 132, y + 150), fill=(214, 206, 186, 255))
        for s, (u, v) in ((im.resize((im.width * 96 // im.height, 96), Image.NEAREST), (0, 0)), (im, (4, 108)), (im, (82, 108))):
            if s.height == 64 and v:
                s = s.resize((48, 48), Image.BILINEAR)
            big.alpha_composite(s, (x + u, y + v))
        d.text((x, y + 152), name.replace("Key_Switch_", "").replace("KEY_WINpad_", "")[:22], fill="white")
    big.convert("RGB").save(path)


if __name__ == "__main__":
    main()

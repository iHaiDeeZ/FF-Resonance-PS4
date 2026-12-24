#!/usr/bin/env python3
"""The README's banner (docs/images/banner.png, 1600x480): a crystal sending out rings of light, and the title.

Original art, drawn here: no game artwork or logo. The lettering is Lato (SIL OFL), from the repository.

    python3 scripts/make-banner.py
"""
import math
import os
import random

from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
FONTS = os.path.join(ROOT, "port", "live", "rt", "gfx", "fonts")
W, H = 1600, 480
K = 2                       # drawn larger, then scaled down for smooth edges
CX, CY = 400, 240           # the crystal's middle
ICE, GOLD = (0x8F, 0xE3, 0xFF), (0xFF, 0xD2, 0x8A)
TEXT, MUTED = (0xEE, 0xF4, 0xFA), (0x9C, 0xB2, 0xCC)


def clear():
    return Image.new("RGBA", (W * K, H * K), (0, 0, 0, 0))


def background():
    img = Image.new("RGBA", (W, H), (0x05, 0x08, 0x14, 255))
    glow = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    d = ImageDraw.Draw(glow)
    d.ellipse((CX - 430, CY - 330, CX + 430, CY + 330), fill=(0x12, 0x3C, 0x74, 255))
    d.ellipse((1120, 330, 1760, 700), fill=(0x4A, 0x30, 0x14, 200))
    return Image.alpha_composite(img, glow.filter(ImageFilter.GaussianBlur(150)))


def rings():
    """Rings of light around the crystal, fainter with the distance, with a wave running along each"""
    layer = clear()
    d = ImageDraw.Draw(layer)
    for i in range(5):
        rx, ry = (118 + 56 * i) * K, (46 + 25 * i) * K
        points = []
        for a in range(0, 721):
            t = math.radians(a / 2)
            wave = 1 + 0.007 * math.sin(t * (10 + 2 * i) + i)
            points.append((CX * K + rx * wave * math.cos(t), (CY + 22) * K + ry * wave * math.sin(t)))
        mix = i / 4
        color = tuple(round(ICE[c] + (GOLD[c] - ICE[c]) * mix) for c in range(3))
        d.line(points, fill=color + (round(215 * (1 - mix) ** 1.3) + 26,), width=round((3.4 - 0.35 * i) * K), joint="curve")
    layer = layer.resize((W, H), Image.LANCZOS)
    return Image.alpha_composite(layer.filter(ImageFilter.GaussianBlur(9)), layer)


def crystal():
    """A tall cut crystal: facets between a top point, an upper and a lower belt, and a bottom point"""
    layer = clear()
    d = ImageDraw.Draw(layer)
    top, bottom = (CX * K, (CY - 186) * K), (CX * K, (CY + 186) * K)
    xs = (-74, -30, 26, 74)
    upper = [((CX + x) * K, (CY - 78 + dy) * K) for x, dy in zip(xs, (0, 16, 16, 0))]
    lower = [((CX + x * 0.9) * K, (CY + 70 + dy) * K) for x, dy in zip(xs, (0, 16, 16, 0))]
    shades = ((0x4F, 0xA8, 0xE8), (0xD9, 0xF6, 0xFF), (0x7C, 0xCB, 0xF6))
    for i, s in enumerate(shades):
        dark = tuple(round(v * 0.78) for v in s)
        light = tuple(min(255, round(v * 1.12)) for v in s)
        d.polygon((top, upper[i], upper[i + 1]), fill=light + (255,))
        d.polygon((upper[i], upper[i + 1], lower[i + 1], lower[i]), fill=s + (255,))
        d.polygon((bottom, lower[i], lower[i + 1]), fill=dark + (255,))
    edges = [(top, p) for p in upper] + [(bottom, p) for p in lower] + list(zip(upper, lower))
    edges += list(zip(upper, upper[1:])) + list(zip(lower, lower[1:]))
    for a, b in edges:
        d.line((a, b), fill=(255, 255, 255, 190), width=2 * K)
    layer = layer.resize((W, H), Image.LANCZOS)
    glow = Image.new("RGBA", (W, H), ICE + (0,))
    glow.putalpha(layer.getchannel("A").filter(ImageFilter.GaussianBlur(34)).point(lambda a: round(a * 0.95)))
    return Image.alpha_composite(glow, layer)


def sparks():
    layer = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    rnd = random.Random(1987)
    for _ in range(90):
        a, r = rnd.uniform(0, 2 * math.pi), rnd.uniform(110, 400)
        x, y, s = CX + r * math.cos(a), CY + r * 0.55 * math.sin(a), rnd.uniform(0.8, 2.6)
        d.ellipse((x - s, y - s, x + s, y + s), fill=rnd.choice((ICE, GOLD, (255, 255, 255))) + (rnd.randint(70, 220),))
    return layer


def gradient_text(img, right, y, text, f, a, b):
    """Right-aligned text filled with a left-to-right gradient, like Crema's title"""
    box = ImageDraw.Draw(img).textbbox((0, 0), text, font=f)
    tw = box[2] - box[0]
    x = right - tw
    mask = Image.new("L", (W, H), 0)
    ImageDraw.Draw(mask).text((x - box[0], y - box[1]), text, font=f, fill=255)
    fill = Image.new("RGBA", (W, H))
    d = ImageDraw.Draw(fill)
    for i in range(tw + 1):
        t = i / max(tw, 1)
        d.line(((x + i, 0), (x + i, H)), fill=tuple(round(a[c] + (b[c] - a[c]) * t) for c in range(3)) + (255,))
    fill.putalpha(mask)
    img.alpha_composite(fill)


def right_text(img, right, y, text, f, fill):
    d = ImageDraw.Draw(img)
    d.text((right - d.textlength(text, font=f), y), text, font=f, fill=fill)


def main():
    img = background()
    for layer in (rings(), sparks(), crystal()):
        img.alpha_composite(layer)
    black, regular = (os.path.join(FONTS, n) for n in ("Lato-Black.ttf", "Lato-Regular.ttf"))
    gradient_text(img, 1520, 142, "FF Resonance", ImageFont.truetype(black, 116), ICE, GOLD)
    right_text(img, 1520, 284, "SWITCH RECOMP", ImageFont.truetype(regular, 40), TEXT)
    right_text(img, 1520, 340, "PS4", ImageFont.truetype(regular, 34), MUTED)
    out = os.path.join(ROOT, "docs", "images")
    os.makedirs(out, exist_ok=True)
    img.convert("RGB").save(os.path.join(out, "banner.png"), optimize=True)
    print("wrote docs/images/banner.png")


if __name__ == "__main__":
    main()

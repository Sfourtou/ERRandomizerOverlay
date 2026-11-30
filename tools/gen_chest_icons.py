#!/usr/bin/env python3
"""Draw the ERTracker chest map marker icons (closed + opened) as 64x64 PNGs.

Flat, outlined, high-contrast style matching the game's map markers: reads
cleanly at 24-40 px on a parchment map. Rendered at 512 px then downscaled
for antialiasing. Output: chest_closed.png / chest_opened.png next to this
script (copy to EROverlay/src/boss/data/engus/ by gen_chest_markers.py).
"""
from PIL import Image, ImageDraw

S = 512  # supersample canvas
OUT = 64

# Palette
OUTLINE = (24, 18, 10, 255)
WOOD = (168, 116, 52, 255)
WOOD_DARK = (128, 84, 36, 255)
WOOD_LIGHT = (198, 146, 76, 255)
BRASS = (222, 176, 84, 255)
BRASS_DARK = (170, 126, 52, 255)
GLOW = (255, 214, 130, 255)
LOCK = (238, 196, 108, 255)
# opened
WOOD_O = (108, 100, 92, 255)
WOOD_O_DARK = (78, 72, 66, 255)
WOOD_O_LIGHT = (134, 124, 114, 255)
BAND_O = (142, 138, 132, 255)
BAND_O_DARK = (104, 100, 96, 255)
INNER = (32, 28, 26, 255)


def base_canvas():
    img = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    return img, ImageDraw.Draw(img)


def rounded_rect(d, box, radius, fill, outline=None, width=0):
    d.rounded_rectangle(box, radius=radius, fill=fill, outline=outline, width=width)


def closed():
    img, d = base_canvas()
    m = 56          # margin
    w = S - 2 * m   # body width
    # subtle glow halo
    d.ellipse([m - 30, m - 30, S - m + 30, S - m + 30], fill=(255, 214, 130, 40))
    # lid (top): rounded box
    lid_h = int(w * 0.42)
    rounded_rect(d, [m, m, m + w, m + lid_h], radius=64, fill=WOOD, outline=OUTLINE, width=14)
    # lid wood band highlight
    d.rounded_rectangle([m + 22, m + 18, m + w - 22, m + lid_h - 20], radius=44, fill=WOOD_LIGHT)
    # brass bands vertical on lid
    band_w = 34
    for bx in (m + 60, m + w - 60 - band_w):
        d.rounded_rectangle([bx, m - 6, bx + band_w, m + lid_h + 8], radius=18, fill=BRASS, outline=OUTLINE, width=8)
    # seam line
    d.line([m, m + lid_h, m + w, m + lid_h], fill=OUTLINE, width=12)
    # body
    body_top = m + lid_h
    body_h = int(w * 0.52)
    rounded_rect(d, [m, body_top, m + w, body_top + body_h], radius=44, fill=WOOD_DARK, outline=OUTLINE, width=14)
    # brass band across body center
    d.rectangle([m, body_top + body_h // 2 - band_w // 2, m + w, body_top + body_h // 2 + band_w // 2], fill=BRASS)
    d.rectangle([m, body_top + body_h // 2 - band_w // 2, m + w, body_top + body_h // 2 - band_w // 2 + 8], fill=OUTLINE)
    d.rectangle([m, body_top + body_h // 2 + band_w // 2 - 8, m + w, body_top + body_h // 2 + band_w // 2], fill=OUTLINE)
    # lock plate
    lw, lh = 84, 96
    lx = m + w // 2 - lw // 2
    ly = body_top + body_h // 2 - lh // 2
    d.rounded_rectangle([lx, ly, lx + lw, ly + lh], radius=20, fill=LOCK, outline=OUTLINE, width=10)
    d.ellipse([lx + lw // 2 - 14, ly + 26, lx + lw // 2 + 14, ly + 54], fill=OUTLINE)
    d.rectangle([lx + lw // 2 - 8, ly + 40, lx + lw // 2 + 8, ly + 74], fill=OUTLINE)
    return img


def opened():
    img, d = base_canvas()
    m = 56
    w = S - 2 * m
    body_top = m + int(w * 0.30)
    body_h = int(w * 0.50)
    # open lid: tilted slab behind/above body
    lid_h = int(w * 0.26)
    rounded_rect(d, [m + 10, m, m + w - 10, m + lid_h], radius=52, fill=WOOD_O_DARK, outline=OUTLINE, width=14)
    d.rounded_rectangle([m + 34, m + 16, m + w - 34, m + lid_h - 16], radius=36, fill=WOOD_O)
    # body
    rounded_rect(d, [m, body_top, m + w, body_top + body_h], radius=44, fill=WOOD_O_DARK, outline=OUTLINE, width=14)
    # empty interior (dark opening)
    inner_m = 26
    d.rounded_rectangle([m + inner_m, body_top + 12, m + w - inner_m, body_top + body_h - inner_m], radius=30, fill=INNER)
    # inner rim highlight
    d.rounded_rectangle([m + inner_m, body_top + 12, m + w - inner_m, body_top + 26], radius=12, fill=BAND_O)
    # metal bands on body sides
    band_w = 30
    for bx in (m + 44, m + w - 44 - band_w):
        d.rounded_rectangle([bx, body_top - 4, bx + band_w, body_top + body_h + 4], radius=16, fill=BAND_O, outline=OUTLINE, width=8)
    return img


def emit(img, path):
    out = img.resize((OUT, OUT), Image.LANCZOS)
    out.save(path)
    print("wrote", path)


if __name__ == "__main__":
    emit(closed(), "chest_closed.png")
    emit(opened(), "chest_opened.png")

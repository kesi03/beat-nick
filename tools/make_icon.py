#!/usr/bin/env python3
"""Draw the Beat Nick tile: sixteen coloured pads over a sunburst, no small text.

SPDX-License-Identifier: Apache-2.0
"""
from pathlib import Path
from PIL import Image, ImageDraw, ImageFilter

OUT = Path(__file__).resolve().parents[1] / "firmware" / "beat-nick" / "icon.png"
W, H = 960, 540


def lerp(a, b, t):
    return tuple(int(round(a[i] + (b[i] - a[i]) * t)) for i in range(3))


def background():
    top, bottom = (250, 206, 122), (143, 70, 48)
    img = Image.new("RGB", (W, H))
    px = img.load()
    for y in range(H):
        t = y / (H - 1)
        row = lerp(top, bottom, t)
        for x in range(W):
            # a soft vignette keeps the middle warm and the corners deep
            dx = (x - W / 2) / (W / 2)
            dy = (y - H / 2) / (H / 2)
            v = max(0.0, 1.0 - 0.28 * (dx * dx + dy * dy))
            px[x, y] = tuple(int(c * v) for c in row)
    return img


def main():
    img = background()
    d = ImageDraw.Draw(img, "RGBA")

    # sunburst behind the motif
    cx, cy = W // 2, H // 2 - 8
    for r in range(250, 40, -18):
        a = int(8 + (250 - r) * 0.16)
        d.ellipse((cx - r, cy - r, cx + r, cy + r), outline=(255, 239, 186, a), width=2)

    # sixteen loop pads, each its own colour: a 4 x 4 grid that reads at tile size
    colours = [
        (255, 205, 99), (249, 166, 72), (237, 126, 68), (210, 91, 76),
        (247, 188, 113), (230, 143, 74), (190, 102, 92), (162, 82, 108),
        (210, 214, 130), (176, 188, 111), (133, 168, 118), (96, 142, 126),
        (244, 178, 158), (205, 146, 170), (142, 130, 190), (88, 116, 170),
    ]
    card = (214, 92, 746, 448)
    d.rounded_rectangle(card, radius=42, fill=(48, 28, 22, 220),
                        outline=(255, 230, 170, 160), width=4)
    d.rounded_rectangle((card[0] + 10, card[1] + 10, card[2] - 10, card[3] - 10),
                        radius=32, outline=(255, 240, 205, 60), width=2)

    pad_w, pad_h, gap_x, gap_y = 82, 48, 18, 18
    grid_w = 4 * pad_w + 3 * gap_x
    grid_h = 4 * pad_h + 3 * gap_y
    ox = (W - grid_w) // 2
    oy = (H - grid_h) // 2 + 4
    for i, colour in enumerate(colours):
        col, row = i % 4, i // 4
        x = ox + col * (pad_w + gap_x)
        y = oy + row * (pad_h + gap_y)
        d.rounded_rectangle((x + 4, y + 7, x + pad_w + 4, y + pad_h + 7),
                            radius=14, fill=(20, 12, 10, 90))
        d.rounded_rectangle((x, y, x + pad_w, y + pad_h), radius=14,
                            fill=colour + (245,), outline=(255, 248, 224, 225), width=3)
        d.rounded_rectangle((x + 8, y + 7, x + pad_w - 8, y + 18), radius=7,
                            fill=(255, 255, 255, 78))
        d.ellipse((x + pad_w - 18, y + pad_h - 16, x + pad_w - 8, y + pad_h - 6),
                  fill=(255, 250, 226, 210))

    # one clean highlight across the top, like a warm studio lamp
    shine = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    sd = ImageDraw.Draw(shine)
    sd.ellipse((210, -260, 750, 180), fill=(255, 236, 170, 42))
    shine = shine.filter(ImageFilter.GaussianBlur(48))
    img = Image.alpha_composite(img.convert("RGBA"), shine).convert("RGB")

    OUT.parent.mkdir(parents=True, exist_ok=True)
    img.save(OUT, "PNG", optimize=True)
    print(f"wrote {OUT} ({OUT.stat().st_size} bytes)")


if __name__ == "__main__":
    main()

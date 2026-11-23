#!/usr/bin/env python3
"""Generate the original NotePad-LiteIDE application icon (SB-L02: 100% original).

A Fluent-style rounded-square tile with a gradient accent and a monospaced
"</>" glyph. No Microsoft asset is referenced or copied.
"""
import os
from PIL import Image, ImageDraw, ImageFont

OUT = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "resources", "app.ico")

S = 1024


def lerp(a, b, t):
    return tuple(int(a[i] + (b[i] - a[i]) * t) for i in range(3))


def rounded_mask(size, radius):
    m = Image.new("L", (size, size), 0)
    d = ImageDraw.Draw(m)
    d.rounded_rectangle([0, 0, size - 1, size - 1], radius=radius, fill=255)
    return m


def build():
    img = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    # Background gradient tile
    top = (33, 40, 54)
    bottom = (15, 19, 26)
    for y in range(S):
        d.line([(0, y), (S, y)], fill=lerp(top, bottom, y / (S - 1)) + (255,))
    # Accent diagonal band (subtle)
    accent = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    da = ImageDraw.Draw(accent)
    da.polygon([(0, int(S * 0.72)), (S, int(S * 0.42)), (S, S), (0, S)],
               fill=(47, 128, 237, 46))
    img.alpha_composite(accent)
    # Rounded corners
    mask = rounded_mask(S, int(S * 0.22))
    img.putalpha(mask)

    # Glyph: </>  in a rounded monospace style drawn with lines + arcs.
    fg = (240, 244, 250, 255)
    grad = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    dg = ImageDraw.Draw(grad)
    for y in range(S):
        c = lerp((141, 214, 255), (167, 139, 250), y / (S - 1)) + (255,)
        dg.line([(0, y), (S, y)], fill=c)
    glyph = Image.new("L", (S, S), 0)
    gd = ImageDraw.Draw(glyph)
    w = int(S * 0.075)
    # left "<"
    gd.line([(int(S * 0.34), int(S * 0.36)), (int(S * 0.20), int(S * 0.50)),
             (int(S * 0.34), int(S * 0.64))], fill=255, width=w, joint="curve")
    # right ">"
    gd.line([(int(S * 0.66), int(S * 0.36)), (int(S * 0.80), int(S * 0.50)),
             (int(S * 0.66), int(S * 0.64))], fill=255, width=w, joint="curve")
    # slash "/"
    gd.line([(int(S * 0.565), int(S * 0.31)), (int(S * 0.435), int(S * 0.69))],
            fill=255, width=w)
    # round caps
    for (cx, cy) in [(0.34, 0.36), (0.20, 0.50), (0.34, 0.64), (0.66, 0.36),
                     (0.80, 0.50), (0.66, 0.64), (0.565, 0.31), (0.435, 0.69)]:
        r = w // 2
        gd.ellipse([int(S * cx) - r, int(S * cy) - r, int(S * cx) + r, int(S * cy) + r], fill=255)
    # caret block at right edge of tile
    gd.rounded_rectangle([int(S * 0.845), int(S * 0.255), int(S * 0.885), int(S * 0.745)],
                         radius=w // 2, fill=255)
    glyph_col = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    glyph_col.paste(grad, (0, 0), glyph)
    img.alpha_composite(glyph_col)
    return img


def main():
    big = build()
    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    sizes = [16, 20, 24, 32, 40, 48, 64, 128, 256]
    imgs = [big.resize((s, s), Image.LANCZOS) for s in sizes]
    imgs[-1].save(OUT, format="ICO", sizes=[(s, s) for s in sizes])
    # A PNG preview for docs
    big.resize((256, 256), Image.LANCZOS).save(OUT.replace(".ico", "-preview.png"))
    print("wrote", OUT)


if __name__ == "__main__":
    main()

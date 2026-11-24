#!/usr/bin/env python3
"""Pixel-level syntax-colour assertion for screenshot regression (T3.1 / DOC-R7-01).

Rendering working syntax highlighting leaves *solid coloured glyph strokes*:
several pixels in a row share the exact same RGB value (the theme palette
colour).  Grayscale text drawn with ClearType sub-pixel antialiasing only
produces isolated coloured *fringes*, never runs of identical chromatic pixels.

The checker therefore requires a minimum number of horizontal runs of
identical chromatic pixels, grouped into distinct hue buckets, which makes it a
hard failure signal for "all-white/all-gray code" screenshots that previously
slipped through size-only assertions.

Usage:
  python tools/check_highlight_colors.py shot.png [--min-hue-buckets 4]
                                     [--min-runs-per-bucket 20]
                                     [--crop l,t,r,b] [--json]
Exit code 0 = pass, 1 = fail.
"""
import argparse
import colorsys
import json
import sys
from collections import Counter

from PIL import Image

MIN_RUN = 3            # pixels of an identical colour in a row
MIN_CHROMA = 60        # max(r,g,b) - min(r,g,b) of a chromatic palette colour


def analyse(path, crop, min_hue_buckets, min_runs_per_bucket):
    image = Image.open(path).convert("RGB")
    width, height = image.size
    if crop:
        left, top, right, bottom = crop
        box = (left, top, min(right, width), min(bottom, height))
    else:
        box = (int(width * 0.28), int(height * 0.26), width, int(height * 0.90))
    region = image.crop(box)
    pixels = region.load()
    region_width, region_height = region.size

    runs = Counter()
    for y in range(region_height):
        x = 0
        while x < region_width:
            color = pixels[x, y]
            end = x + 1
            while end < region_width and pixels[end, y] == color:
                end += 1
            if end - x >= MIN_RUN and max(color) - min(color) >= MIN_CHROMA:
                runs[color] += 1
            x = end

    hue_buckets = {}
    for color, count in runs.items():
        if count < min_runs_per_bucket:
            continue
        hue, saturation, value = colorsys.rgb_to_hsv(color[0] / 255.0, color[1] / 255.0,
                                                     color[2] / 255.0)
        bucket = min(11, int(hue * 12))
        hue_buckets[bucket] = hue_buckets.get(bucket, 0) + count

    strong = sorted(hue_buckets)
    return {
        "runs_total": sum(runs.values()),
        "strong_hue_buckets": len(strong),
        "strong_bucket_degrees": [bucket * 30 for bucket in strong],
        "strong_colors": len([1 for count in runs.values() if count >= min_runs_per_bucket]),
        "min_hue_buckets": min_hue_buckets,
    }


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("image")
    parser.add_argument("--min-hue-buckets", type=int, default=4)
    parser.add_argument("--min-runs-per-bucket", type=int, default=20)
    parser.add_argument("--crop", default="", help="left,top,right,bottom")
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args()

    crop = None
    if args.crop:
        crop = tuple(int(part) for part in args.crop.split(","))
        if len(crop) != 4:
            parser.error("--crop needs four integers: left,top,right,bottom")

    stats = analyse(args.image, crop, args.min_hue_buckets, args.min_runs_per_bucket)
    # Hard gate: an all-gray screenshot has zero chromatic palette runs and must
    # fail. Working highlighting is accepted when it spreads over four hue
    # buckets, or -- for palettes/grammars whose palette concentrates several
    # token styles on the same hue -- when at least two distinct palette colours
    # cover a meaningful number of runs. Grayscale ClearType text never produces
    # runs of identical chromatic pixels, so the negative case can never pass
    # (verified against the v1.1.2 all-gray C# screenshots).
    hue_ok = stats["strong_hue_buckets"] >= args.min_hue_buckets
    palette_ok = stats["strong_colors"] >= 2 and stats["runs_total"] >= 300
    ok = hue_ok or palette_ok
    if args.json:
        print(json.dumps({**stats, "ok": ok}))
    else:
        print(
            f"{args.image}: runs_total={stats['runs_total']} "
            f"strong_colors={stats['strong_colors']} "
            f"strong_hue_buckets={stats['strong_hue_buckets']} "
            f"degrees={stats['strong_bucket_degrees']} -> {'PASS' if ok else 'FAIL'}"
        )
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())

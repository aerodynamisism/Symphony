#!/usr/bin/env python3
"""Compare two sets of frames with one colour measure, and print a numeric diff.

The measure is the one the port's own frame investigation already used
(docs/GRAPHICS.md, scripts/reference_probe.sh): every sampled pixel is reduced to
5 bits per channel, and a frame is described by

    colours      distinct 5-bit colours in the frame
    band_colours distinct 5-bit colours in the central third of the screen
    lit          percentage of sampled pixels that are not black

`colours == 1` is a cleared screen, not an image, which is what separates "the
renderer presented something" from "the renderer presented black".

Both sides are measured with this same function, so the diff means the same thing
whether the frames came from `out/frames` (the port) or from an emulator capture.

Usage:
    python3 tools/frame_compare.py out/frames --against out/ref-1/frames
    python3 tools/frame_compare.py A B --json
    python3 tools/frame_compare.py A --json          # one side, just the measurement
"""

from __future__ import annotations

import argparse
import glob
import json
import sys
from pathlib import Path

try:
    from PIL import Image
except ImportError:  # pragma: no cover - reported, not hidden
    Image = None

STEP = 4  # sample every 4th pixel in each direction


def measure(path: Path) -> dict:
    im = Image.open(path).convert("RGB")
    w, h = im.size
    px = im.load()
    colours: set[tuple[int, int, int]] = set()
    band: set[tuple[int, int, int]] = set()
    lit = 0
    sampled = 0
    for y in range(0, h, STEP):
        in_band = h // 3 <= y < h * 2 // 3
        for x in range(0, w, STEP):
            r, g, b = px[x, y]
            key = (r >> 3, g >> 3, b >> 3)
            colours.add(key)
            if in_band:
                band.add(key)
            if r | g | b:
                lit += 1
            sampled += 1
    return {
        "file": str(path),
        "width": w,
        "height": h,
        "colours": len(colours),
        "band_colours": len(band),
        "lit": 100.0 * lit / sampled if sampled else 0.0,
    }


def summarise(rows: list[dict]) -> dict:
    if not rows:
        return {"frames": 0, "best_colours": 0, "median_colours": 0, "median_lit": 0.0,
                "coloured_frames": 0}
    colours = sorted(r["colours"] for r in rows)
    lits = sorted(r["lit"] for r in rows)
    mid = len(colours) // 2
    return {
        "frames": len(rows),
        "best_colours": colours[-1],
        "median_colours": colours[mid],
        "median_lit": lits[mid],
        "coloured_frames": sum(1 for r in rows if r["colours"] > 1),
    }


def load(pattern_or_dir: str) -> list[dict]:
    p = Path(pattern_or_dir)
    if p.is_dir():
        files = sorted(glob.glob(str(p / "*.png")) + glob.glob(str(p / "*.ppm")))
    else:
        files = sorted(glob.glob(pattern_or_dir))
    return [measure(Path(f)) for f in files]


def compare(a: str, b: str) -> int:
    rows_a, rows_b = load(a), load(b)
    sa, sb = summarise(rows_a), summarise(rows_b)
    print(f"A {a}: frames={sa['frames']} coloured={sa['coloured_frames']} "
          f"best_colours={sa['best_colours']} median_colours={sa['median_colours']} "
          f"median_lit={sa['median_lit']:.1f}%")
    print(f"B {b}: frames={sb['frames']} coloured={sb['coloured_frames']} "
          f"best_colours={sb['best_colours']} median_colours={sb['median_colours']} "
          f"median_lit={sb['median_lit']:.1f}%")

    if not rows_a or not rows_b:
        missing = "A" if not rows_a else "B"
        print(f"DIFF: {missing} has no frames, so no diff can be computed", file=sys.stderr)
        return 1

    d_colours = sb["median_colours"] - sa["median_colours"]
    d_lit = sb["median_lit"] - sa["median_lit"]
    # Ratio of the colour measure, the way a "how much of the image matches" number
    # is usually read: 1.0 means the two sides carry the same colour richness.
    hi = max(sa["median_colours"], sb["median_colours"])
    ratio = (min(sa["median_colours"], sb["median_colours"]) / hi) if hi else 0.0
    print(f"DIFF median_colours {d_colours:+d} (B-A)  colour_ratio {ratio:.3f}  "
          f"median_lit {d_lit:+.1f} pp")
    if sa["coloured_frames"] and sb["coloured_frames"]:
        print("both sides presented a rendered image (colours > 1)")
    elif not sa["coloured_frames"] and not sb["coloured_frames"]:
        print("neither side presented more than a cleared frame (colours == 1)")
    elif not sb["coloured_frames"]:
        print("B presented only cleared frames: the second side did not render")
    else:
        print("A presented only cleared frames: the first side did not render")
    return 0


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("a", help="frame directory or glob (the port's out/frames)")
    ap.add_argument("--against", "-b", dest="b", help="the other side's frames")
    ap.add_argument("--json", action="store_true", help="machine-readable output")
    ap.add_argument("--limit", type=int, default=0, help="measure at most N frames per side")
    args = ap.parse_args(argv)

    if Image is None:
        print("PIL (Pillow) is required to read frames", file=sys.stderr)
        return 2

    if not Path(args.a).exists() and not glob.glob(args.a):
        print(f"no frames at {args.a}", file=sys.stderr)
        return 2

    if args.json and not args.b:
        rows = load(args.a)
        json.dump({"frames": rows, "summary": summarise(rows)}, sys.stdout, indent=2)
        print()
        return 0

    if not args.b:
        rows = load(args.a)
        s = summarise(rows)
        print(f"{args.a}: frames={s['frames']} coloured={s['coloured_frames']} "
              f"best_colours={s['best_colours']} median_colours={s['median_colours']} "
              f"median_lit={s['median_lit']:.1f}%")
        return 0 if s["frames"] else 1

    return compare(args.a, args.b)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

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
whether the frames came from `out/frames/current` (the port) or from an emulator capture.

Usage:
    python3 tools/frame_compare.py out/frames/current --against out/frames/reference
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


def first_size(pattern_or_dir: str) -> tuple[int, int] | None:
    """The pixel size of a capture's first frame, or None when it has none."""
    p = Path(pattern_or_dir)
    if p.is_dir():
        files = sorted(glob.glob(str(p / "*.png")) + glob.glob(str(p / "*.ppm")))
    else:
        files = sorted(glob.glob(pattern_or_dir))
    if not files:
        return None
    with Image.open(files[0]) as im:
        return im.size


def measure(path: Path, size: tuple[int, int] | None = None) -> dict:
    im = Image.open(path).convert("RGB")
    native = im.size
    # Two captures are only comparable at one pixel grid. The port presents 1920x1080 and the
    # reference sweep is 1280x720, so measuring each side at its own size samples different
    # pixels, reports a colour count that depends on resolution rather than on the picture, and
    # read as "the port's art is 1.6x too big" when the two images only differed in size
    # (measured 2026-12-12 (it)). The larger side is resampled to the smaller one's grid.
    if size is not None and native != size:
        im = im.resize(size, Image.BILINEAR)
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
        "native_width": native[0],
        "native_height": native[1],
        "colours": len(colours),
        "band_colours": len(band),
        "lit": 100.0 * lit / sampled if sampled else 0.0,
    }


def summarise(rows: list[dict]) -> dict:
    """One frame set in the measures the port's investigation uses.

    `median_lit` is the median over *all* captured flips, and for the port it is 0.0 % by
    construction: most flips of a boot are the pre-load black ones, so a median taken over them
    cannot move when the post-load picture improves. That is why this summary also reports the
    picture the capture actually ends on (`last_*`), the best lit flip (`best_lit`) and the median
    over the flips that carry an image (`median_lit_lit`). A frame claim is read from those, and
    the median keeps its old meaning for the reference capture, whose every flip is lit.
    """
    if not rows:
        return {"frames": 0, "best_colours": 0, "median_colours": 0, "median_lit": 0.0,
                "coloured_frames": 0, "best_lit": 0.0, "last_colours": 0, "last_lit": 0.0,
                "median_lit_lit": 0.0, "lit_frames": 0}
    colours = sorted(r["colours"] for r in rows)
    lits = sorted(r["lit"] for r in rows)
    lit_rows = sorted(r["lit"] for r in rows if r["colours"] > 1)
    mid = len(colours) // 2
    return {
        "frames": len(rows),
        "best_colours": colours[-1],
        "median_colours": colours[mid],
        "median_lit": lits[mid],
        "coloured_frames": sum(1 for r in rows if r["colours"] > 1),
        "best_lit": lits[-1],
        "last_colours": rows[-1]["colours"],
        "last_lit": rows[-1]["lit"],
        "lit_frames": len(lit_rows),
        "median_lit_lit": lit_rows[len(lit_rows) // 2] if lit_rows else 0.0,
    }


def load(pattern_or_dir: str, size: tuple[int, int] | None = None) -> list[dict]:
    p = Path(pattern_or_dir)
    if p.is_dir():
        files = sorted(glob.glob(str(p / "*.png")) + glob.glob(str(p / "*.ppm")))
    else:
        files = sorted(glob.glob(pattern_or_dir))
    rows = []
    for f in files:
        try:
            rows.append(measure(Path(f), size))
        except OSError as exc:
            # A capture can end mid-write: the last PNG of a run that hit its timeout is often
            # truncated. Skipping it is not a weakened measure - it is one frame fewer - but a
            # crash here would hide the whole capture, so the skip is reported.
            print(f"skipping unreadable frame {f}: {exc}", file=sys.stderr)
    return rows


def compare(a: str, b: str) -> int:
    # One grid for both sides: the smaller capture's own size, so no side gains invented detail.
    size_a, size_b = first_size(a), first_size(b)
    common: tuple[int, int] | None = None
    if size_a and size_b and size_a != size_b:
        if abs(size_a[0] / size_a[1] - size_b[0] / size_b[1]) > 0.01:
            # Different shapes cannot share a grid: resampling one to the other stretches it and
            # invents a picture neither capture holds. Report the two grids and leave them alone.
            print(f"grids differ and the shapes do not match: A {size_a[0]}x{size_a[1]}, "
                  f"B {size_b[0]}x{size_b[1]} - measured at their own sizes")
        else:
            common = size_a if size_a[0] * size_a[1] <= size_b[0] * size_b[1] else size_b
            print(f"resampled to one grid: A {size_a[0]}x{size_a[1]}, B {size_b[0]}x{size_b[1]} "
                  f"-> both measured at {common[0]}x{common[1]}")
    rows_a, rows_b = load(a, common), load(b, common)
    sa, sb = summarise(rows_a), summarise(rows_b)
    # The headline carries the lit-only median beside the all-flip one: a boot's capture is mostly
    # pre-load black, so the all-flip median is 0.0 % for any post-load picture and cannot move.
    print(f"A {a}: frames={sa['frames']} coloured={sa['coloured_frames']} "
          f"best_colours={sa['best_colours']} median_colours={sa['median_colours']} "
          f"median_lit={sa['median_lit']:.1f}% median_lit_over_lit={sa['median_lit_lit']:.1f}%")
    print(f"  A picture: last_colours={sa['last_colours']} last_lit={sa['last_lit']:.1f}% "
          f"best_lit={sa['best_lit']:.1f}% lit_frames={sa['lit_frames']}")
    print(f"B {b}: frames={sb['frames']} coloured={sb['coloured_frames']} "
          f"best_colours={sb['best_colours']} median_colours={sb['median_colours']} "
          f"median_lit={sb['median_lit']:.1f}% median_lit_over_lit={sb['median_lit_lit']:.1f}%")
    print(f"  B picture: last_colours={sb['last_colours']} last_lit={sb['last_lit']:.1f}% "
          f"best_lit={sb['best_lit']:.1f}% lit_frames={sb['lit_frames']}")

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
    print(f"DIFF picture: last_lit {sb['last_lit'] - sa['last_lit']:+.1f} pp  "
          f"last_colours {sb['last_colours'] - sa['last_colours']:+d} (B-A)")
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
    ap.add_argument("a", help="frame directory or glob (the port's out/frames/current)")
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

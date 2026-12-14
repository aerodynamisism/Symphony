#!/usr/bin/env python3
"""Re-derives the raster stage's coverage and placement from the captured bytes.

`P2_GPU_XFORM=1 P2_GPU_RASTER=1 ./build/src/p2boot CUSA00743 --timeout 12` writes the
first draw's inputs to `out/xform/` (`vertices.bin`, `constants.bin`, `vs.bin`) and the
raster stage's own numbers to `out/xform/raster.txt` (colour, coverage, bounding box,
the viewport it applied, the target address and the surface geometry).

This tool does not trust those numbers: it re-runs the guest's transform, re-derives the
screen-space quad, re-computes which pixel centres the two strip triangles cover and the
bounding box of that coverage, and compares the result with what the run recorded. It
also decodes the presented frame (`out/frames/current/frame-0000.png`, written with stored
deflate blocks so no decompressor is needed) and reports how many of its pixels are
non-black, which is a separate fact from the coverage: the guest's colour target is not
necessarily the surface the flip presents.

Usage: python3 tools/gpu_raster.py [xform dir] [frame png]
Exit status: 0 when the re-derivation matches the recorded coverage and box, 1 otherwise.
"""

import os
import struct
import sys
import zlib

VIEWPORT_REGS = ("xscale", "xoffset", "yscale", "yoffset")


def read_draw(dir_path: str) -> dict[str, str]:
    values = {}
    path = os.path.join(dir_path, "raster.txt")
    if not os.path.exists(path):
        return values
    with open(path) as f:
        for line in f:
            if "=" in line:
                k, v = line.strip().split("=", 1)
                values[k] = v
    return values


def clip_positions(dir_path: str) -> list[list[float]]:
    """Runs the guest transform again: constants are four float4 rows, applied as a
    column-vector multiply, exactly as the program's twelve V_MAC_F32 order implies."""
    constants = open(os.path.join(dir_path, "constants.bin"), "rb").read()
    matrix = list(struct.unpack("<16f", constants[:64]))
    vertices = open(os.path.join(dir_path, "vertices.bin"), "rb").read()
    draw = read_draw(dir_path)
    stride = int(draw.get("stride", "32"))
    count = int(draw.get("vertices", str(len(vertices) // stride)))
    out = []
    for i in range(count):
        x, y, z, w = struct.unpack_from("<4f", vertices, i * stride)
        out.append([matrix[0 * 4 + j] * x + matrix[1 * 4 + j] * y + matrix[2 * 4 + j] * z +
                    matrix[3 * 4 + j] * w for j in range(4)])
    return out


def rasterise(clip: list[list[float]], xs: float, xo: float, ys: float, yo: float,
              width: int, height: int) -> tuple[int, tuple[int, int, int, int]]:
    """Edge-function coverage of the strip's triangles at pixel centres."""
    screen = [(p[0] * xs + xo, p[1] * ys + yo) for p in clip]
    covered = 0
    x0, y0, x1, y1 = width, height, -1, -1
    for t in range(len(screen) - 2):
        ax, ay = screen[t]
        bx, by = screen[t + 1]
        cx, cy = screen[t + 2]
        area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax)
        if area == 0.0:
            continue
        for py in range(max(0, int(min(ay, by, cy)) - 1), min(height, int(max(ay, by, cy)) + 2)):
            for px in range(max(0, int(min(ax, bx, cx)) - 1), min(width, int(max(ax, bx, cx)) + 2)):
                sx, sy = px + 0.5, py + 0.5
                e0 = ((cx - bx) * (sy - by) - (cy - by) * (sx - bx)) / area
                e1 = ((ax - cx) * (sy - cy) - (ay - cy) * (sx - cx)) / area
                e2 = ((bx - ax) * (sy - ay) - (by - ay) * (sx - ax)) / area
                if (e0 < 0 or e1 < 0 or e2 < 0) and (e0 > 0 or e1 > 0 or e2 > 0):
                    continue
                covered += 1
                x0, y0 = min(x0, px), min(y0, py)
                x1, y1 = max(x1, px), max(y1, py)
    return covered, (x0, y0, x1, y1)


def png_rgb(path: str) -> tuple[int, int, list[bytes]]:
    """Decodes the frame PNG this runtime writes: truecolour, filter 0, stored deflate."""
    data = open(path, "rb").read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise SystemExit(f"{path}: not a PNG")
    at = 8
    width = height = 0
    idat = b""
    while at + 8 <= len(data):
        length = struct.unpack(">I", data[at:at + 4])[0]
        kind = data[at + 4:at + 8]
        body = data[at + 8:at + 8 + length]
        if kind == b"IHDR":
            width, height = struct.unpack(">II", body[:8])
        elif kind == b"IDAT":
            idat += body
        at += 12 + length
    raw = zlib.decompress(idat)
    stride = 1 + width * 3
    rows = [raw[y * stride + 1:(y + 1) * stride] for y in range(height)]
    return width, height, rows


def main(argv: list[str]) -> int:
    dir_path = argv[1] if len(argv) > 1 else "work/xform"
    frame = argv[2] if len(argv) > 2 else "out/frames/current/frame-0000.png"
    if not os.path.isdir(dir_path):
        print(f"no such directory: {dir_path}", file=sys.stderr)
        print("run once with P2_GPU_XFORM=1 P2_GPU_RASTER=1 to write it", file=sys.stderr)
        return 1
    draw = read_draw(dir_path)
    if not draw:
        print(f"{dir_path}/raster.txt missing: the run did not reach the raster stage",
              file=sys.stderr)
        return 1
    width, height = int(draw["width"]), int(draw["height"])
    clip = clip_positions(dir_path)
    xs, xo, ys, yo = (float(draw[k]) for k in VIEWPORT_REGS)
    covered, box = rasterise(clip, xs, xo, ys, yo, width, height)
    print(f"== {dir_path}: {len(clip)} vertex(es), viewport xscale {xs:g} offset {xo:g} "
          f"yscale {ys:g} offset {yo:g} on {width}x{height}")
    for i, p in enumerate(clip):
        print(f"   vertex {i}: clip ({', '.join('%g' % v for v in p)}) -> screen "
              f"({p[0] * xs + xo:g}, {p[1] * ys + yo:g})")
    print(f"   re-derived: {max(0, len(clip) - 2)} triangle(s), {covered} sample(s), "
          f"bbox {box}")

    recorded = (int(draw["coverage"]), tuple(int(v) for v in draw["bbox"].split(",")))
    match = (covered, box) == recorded
    print(f"   recorded by the run: {recorded[0]} sample(s), bbox {recorded[1]} -> "
          f"{'match' if match else 'MISMATCH'}")

    if os.path.exists(frame):
        fw, fh, rows = png_rgb(frame)
        non_black = 0
        fbox = [fw, fh, -1, -1]
        for y, row in enumerate(rows):
            for x in range(fw):
                r, g, b = row[x * 3:x * 3 + 3]
                if r or g or b:
                    non_black += 1
                    fbox = [min(fbox[0], x), min(fbox[1], y), max(fbox[2], x), max(fbox[3], y)]
        print(f"   presented frame {frame}: {fw}x{fh}, {non_black} non-black pixel(s)"
              + (f", bbox {tuple(fbox)}" if non_black else ""))
        target = int(draw.get("target", "0"), 16)
        print(f"   the draw wrote colour {draw.get('colour')} into target 0x{target:x}; "
              f"{'that is not the surface the flip presents' if not non_black else 'pixels reached the presented surface'}")
    else:
        print(f"   no presented frame at {frame}")
    return 0 if match else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))

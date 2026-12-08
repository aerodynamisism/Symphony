#!/usr/bin/env python3
"""Render docs/boot-progress.png from docs/boot-progress.json.

Run after any pass that changes a measured number (see AGENTS.md): edit the
JSON from observed evidence, then run this script. The image is never
hand-written.

Standard library only, by the scripts/ rule: the PNG encoder and the 5x7 font
are here rather than in Pillow. 1920x1080, dark dashboard, one row per layer:
name, percentage, bar, and the one-line evidence for it. The hero carries the
overall figure and the exact place the boot currently stops; the cards under the
rows carry the single next measurement and what was verified for this commit.

Every string is word-wrapped to its column and the row count, canvas and card
geometry are asserted before the file is written, so a bad edit fails here
instead of producing a picture that lies. The finished PNG is re-opened and its
IHDR dimensions checked against the canvas.

  python3 scripts/progress_image.py            # --check, then render
  python3 scripts/progress_image.py --check    # validate the JSON only
"""
from __future__ import annotations

import argparse
import datetime
import json
import struct
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DATA = ROOT / "docs" / "boot-progress.json"
OUT = ROOT / "docs" / "boot-progress.png"

W, H = 1920, 1080
M = 56

BG = (16, 18, 24)
CARD = (24, 27, 34)
ROW_CARD = (27, 31, 39)
EDGE = (48, 54, 66)
TRACK = (40, 45, 56)
TEXT = (234, 238, 246)
MUTED = (156, 163, 178)
DIM = (122, 129, 144)
ACCENT = (124, 213, 245)
GREEN = (94, 206, 122)
AMBER = (240, 200, 92)
ORANGE = (242, 148, 78)
GREY = (110, 116, 130)

# 5x7 glyphs, one byte per row, bit 4 = leftmost column.
FONT: dict[str, tuple[int, ...]] = {
    " ": (0, 0, 0, 0, 0, 0, 0),
    "A": (0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11),
    "B": (0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E),
    "C": (0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E),
    "D": (0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E),
    "E": (0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F),
    "F": (0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10),
    "G": (0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F),
    "H": (0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11),
    "I": (0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E),
    "J": (0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C),
    "K": (0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11),
    "L": (0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F),
    "M": (0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11),
    "N": (0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11),
    "O": (0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E),
    "P": (0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10),
    "Q": (0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D),
    "R": (0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11),
    "S": (0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E),
    "T": (0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04),
    "U": (0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E),
    "V": (0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04),
    "W": (0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11),
    "X": (0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11),
    "Y": (0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04),
    "Z": (0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F),
    "0": (0x0E, 0x13, 0x15, 0x15, 0x19, 0x11, 0x0E),
    "1": (0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E),
    "2": (0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F),
    "3": (0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E),
    "4": (0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02),
    "5": (0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E),
    "6": (0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E),
    "7": (0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08),
    "8": (0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E),
    "9": (0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C),
    ".": (0, 0, 0, 0, 0, 0x0C, 0x0C),
    ",": (0, 0, 0, 0, 0x0C, 0x04, 0x08),
    ":": (0, 0x0C, 0x0C, 0, 0x0C, 0x0C, 0),
    ";": (0, 0x0C, 0x0C, 0, 0x0C, 0x04, 0x08),
    "-": (0, 0, 0, 0x1F, 0, 0, 0),
    "_": (0, 0, 0, 0, 0, 0, 0x1F),
    "/": (0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10),
    "\\": (0x10, 0x08, 0x08, 0x04, 0x02, 0x02, 0x01),
    "%": (0x11, 0x12, 0x04, 0x04, 0x08, 0x09, 0x11),
    "(": (0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02),
    ")": (0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08),
    "[": (0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E),
    "]": (0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E),
    "+": (0, 0x04, 0x04, 0x1F, 0x04, 0x04, 0),
    "=": (0, 0, 0x1F, 0, 0x1F, 0, 0),
    "!": (0x04, 0x04, 0x04, 0x04, 0x04, 0, 0x04),
    "?": (0x0E, 0x11, 0x01, 0x02, 0x04, 0, 0x04),
    "'": (0x04, 0x04, 0, 0, 0, 0, 0),
    '"': (0x0A, 0x0A, 0, 0, 0, 0, 0),
    "#": (0x0A, 0x1F, 0x0A, 0x0A, 0x1F, 0x0A, 0),
    "*": (0, 0x0A, 0x04, 0x1F, 0x04, 0x0A, 0),
    "<": (0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02),
    ">": (0x10, 0x08, 0x04, 0x02, 0x04, 0x08, 0x10),
    "|": (0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04),
    "x": (0, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0),
}

SPACING = 1  # blank glyph columns between characters
ROW_H = 64
ROWS_Y = 300
CARD_H = 56  # a row card: name, bar, evidence line
CARD_Y, CARDS_H = 876, 118
HERO_Y, HERO_H = 112, 160
FOOT_Y = 1040
LINE = 20  # wrapped body line height at scale 2


class Canvas:
    def __init__(self, w: int, h: int, bg: tuple[int, int, int]) -> None:
        self.w, self.h = w, h
        self.px = bytearray(bytes(bg) * (w * h))

    def rect(self, x: int, y: int, w: int, h: int, color: tuple[int, int, int]) -> None:
        x0, y0 = max(0, x), max(0, y)
        x1, y1 = min(self.w, x + w), min(self.h, y + h)
        if x1 <= x0 or y1 <= y0:
            return
        row = bytes(color) * (x1 - x0)
        for yy in range(y0, y1):
            i = (yy * self.w + x0) * 3
            self.px[i:i + len(row)] = row

    def frame(self, x: int, y: int, w: int, h: int, fill=CARD, edge=EDGE) -> None:
        self.rect(x, y, w, h, fill)
        self.rect(x, y, w, 1, edge)
        self.rect(x, y + h - 1, w, 1, edge)
        self.rect(x, y, 1, h, edge)
        self.rect(x + w - 1, y, 1, h, edge)

    def text(self, x: int, y: int, s: str, scale: int = 2, color=TEXT) -> int:
        """Draw `s` at (x, y); returns the advance used. Unknown bytes draw '?'."""
        cx = x
        for ch in s:
            glyph = FONT.get(ch.upper())
            if glyph is None:
                glyph = FONT["?"]
            for ry, bits in enumerate(glyph):
                if not bits:
                    continue
                for col in range(5):
                    if bits & (1 << (4 - col)):
                        self.rect(cx + col * scale, y + ry * scale, scale, scale, color)
            cx += (5 + SPACING) * scale
        return cx - x

    def to_png(self, path: Path) -> None:
        raw = bytearray()
        stride = self.w * 3
        for y in range(self.h):
            raw.append(0)  # filter: none
            raw += self.px[y * stride:(y + 1) * stride]
        body = zlib.compress(bytes(raw), 9)

        def chunk(tag: bytes, data: bytes) -> bytes:
            return (struct.pack(">I", len(data)) + tag + data
                    + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))

        ihdr = struct.pack(">IIBBBBB", self.w, self.h, 8, 2, 0, 0, 0)
        path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr)
                         + chunk(b"IDAT", body) + chunk(b"IEND", b""))


def width_of(s: str, scale: int) -> int:
    return max(0, len(s) * (5 + SPACING) * scale - SPACING * scale)


def wrap(s: str, max_px: int, scale: int) -> list[str]:
    """Greedy wrap on spaces; a single over-long word is split by characters."""
    per_char = (5 + SPACING) * scale
    limit = max(1, max_px // per_char)
    lines: list[str] = []
    cur = ""
    for word in s.split():
        if len(word) > limit:
            if cur:
                lines.append(cur)
                cur = ""
            while len(word) > limit:
                lines.append(word[:limit])
                word = word[limit:]
            cur = word
            continue
        cand = word if not cur else cur + " " + word
        if len(cand) <= limit:
            cur = cand
        else:
            lines.append(cur)
            cur = word
    if cur:
        lines.append(cur)
    return lines


def row_line(layer: dict) -> str:
    """The one evidence line under a layer's bar."""
    gap = layer["gap"]
    return layer["detail"] if gap.startswith("none") else f"{layer['detail']}  GAP: {gap}"


def tone(value: float) -> tuple[int, int, int]:
    if value >= 95:
        return GREEN
    if value >= 40:
        return ACCENT
    if value > 0:
        return AMBER
    return GREY


def load() -> dict:
    data = json.loads(DATA.read_text(encoding="utf-8"))
    for key in ("title", "subtitle", "updated", "overall", "stop", "layers",
                "next_measurement", "verified", "phases"):
        if key not in data:
            raise SystemExit(f"{DATA}: missing {key!r}")
    layers = data["layers"]
    if not 1 <= len(layers) <= 9:
        raise SystemExit(f"{DATA}: {len(layers)} layers; the frame fits 9")
    for layer in layers:
        for key in ("name", "value", "detail", "gap"):
            if key not in layer:
                raise SystemExit(f"{DATA}: layer missing {key!r}: {layer}")
        if not 0 <= float(layer["value"]) <= 100:
            raise SystemExit(f"{DATA}: value out of range: {layer['name']}")
    mean = sum(float(x["value"]) for x in layers) / len(layers)
    stated = float(data["overall"]["value"])
    if abs(mean - stated) > 0.05:
        raise SystemExit(
            f"{DATA}: overall {stated} != mean of layers {mean:.2f}; "
            "the picture would contradict the rows")
    return data


def check(data: dict) -> None:
    """Everything that can be wrong with the JSON before a pixel is drawn."""
    rows = ROWS_Y + (len(data["layers"]) - 1) * ROW_H + CARD_H
    if rows > CARD_Y - 8:
        raise SystemExit(f"rows end at {rows}, cards start at {CARD_Y}")
    if len(data["phases"]) * 300 > W - 2 * M:
        raise SystemExit("the phase strip is wider than the canvas")
    col = W - 2 * M - 32
    for layer in data["layers"]:
        line = row_line(layer)
        if len(wrap(line, col, 2)) > 1:
            raise SystemExit(
                f"row line needs more than one line: {layer['name']} "
                f"({len(line)} chars, {col // 12} fit)")
    if len(wrap(data["stop"], 960, 2)) > 4:
        raise SystemExit("hero stop note needs more than 4 lines")
    if len(wrap(data["next_measurement"], 848, 2)) > 3:
        raise SystemExit("next measurement needs more than 3 lines")
    if len(data["verified"]) > 3:
        raise SystemExit("the verified card fits 3 lines")
    for line in data["verified"]:
        if len(wrap(line, 872, 2)) > 1:
            raise SystemExit(f"verified line too long: {line}")
    if len(data["phases"]) > 6:
        raise SystemExit("the phase strip fits 6 entries")


def render(data: dict) -> Canvas:
    c = Canvas(W, H, BG)
    overall = data["overall"]

    c.text(M, 34, data["title"], 3, TEXT)
    c.text(M, 78, data["subtitle"], 2, MUTED)

    # Hero: the overall figure, the gates, and where the boot stops.
    c.frame(M, HERO_Y, W - 2 * M, HERO_H)
    c.text(M + 28, HERO_Y + 16, f"{float(overall['value']):.1f}%", 8,
           tone(float(overall["value"])))
    c.text(M + 28, HERO_Y + 82, overall["label"].upper(), 2, TEXT)
    for i, line in enumerate(wrap(overall["note"].upper(), 352, 1)[:2]):
        c.text(M + 28, HERO_Y + 104 + i * 12, line, 1, DIM)
    c.rect(M + 392, HERO_Y + 20, 1, HERO_H - 40, EDGE)

    gates = data["gates"]
    c.text(M + 428, HERO_Y + 22, "GATES", 2, DIM)
    c.text(M + 428, HERO_Y + 46, f"{gates['met']} / {gates['of']}", 4, AMBER)
    c.rect(M + 620, HERO_Y + 20, 1, HERO_H - 40, EDGE)

    c.text(M + 656, HERO_Y + 18, "WHERE IT STOPS", 2, DIM)
    for i, line in enumerate(wrap(data["stop"], 960, 2)):
        c.text(M + 656, HERO_Y + 42 + i * LINE, line, 2, TEXT)

    # One row per layer: name, percentage, bar, evidence line.
    c.text(M, ROWS_Y - 18, "LAYERS", 2, DIM)
    c.text(W - M - width_of("VALUE, NOT PLAYABILITY", 1), ROWS_Y - 12,
           "VALUE, NOT PLAYABILITY", 1, DIM)
    for i, layer in enumerate(data["layers"]):
        y = ROWS_Y + i * ROW_H
        value = float(layer["value"])
        c.rect(M, y, W - 2 * M, CARD_H, ROW_CARD)
        c.rect(M, y + CARD_H - 1, W - 2 * M, 1, EDGE)
        c.text(M + 16, y + 5, layer["name"], 2, TEXT)
        pct = f"{value:.0f}%"
        c.text(W - M - 16 - width_of(pct, 2), y + 5, pct, 2, tone(value))
        c.rect(M + 16, y + 24, W - 2 * M - 32, 8, TRACK)
        fill = round((W - 2 * M - 32) * value / 100.0)
        if fill:
            c.rect(M + 16, y + 24, fill, 8, tone(value))
        c.text(M + 16, y + 36, row_line(layer), 2, MUTED)

    # Next measurement, and what was verified for this state.
    lw = 880
    c.frame(M, CARD_Y, lw, CARDS_H)
    c.text(M + 16, CARD_Y + 12, "NEXT MEASUREMENT", 2, ACCENT)
    for i, line in enumerate(wrap(data["next_measurement"], lw - 32, 2)):
        c.text(M + 16, CARD_Y + 34 + i * LINE, line, 2, TEXT)

    rx = M + lw + 24
    rw = W - M - rx
    c.frame(rx, CARD_Y, rw, CARDS_H)
    c.text(rx + 16, CARD_Y + 12, "VERIFIED", 2, GREEN)
    for i, line in enumerate(data["verified"]):
        c.text(rx + 16, CARD_Y + 34 + i * LINE, f"- {line}", 2, TEXT)

    for i, phase in enumerate(data["phases"]):
        x = M + i * 300
        state = phase["state"].upper()
        color = GREEN if state == "DONE" else (AMBER if "PROGRESS" in state else GREY)
        c.text(x, FOOT_Y - 30, phase["name"].upper(), 1, DIM)
        c.text(x, FOOT_Y - 20, state, 1, color)

    stamp = datetime.date.today().isoformat()
    c.text(M, FOOT_Y + 12,
           f"GENERATED {stamp} . scripts/progress_image.py . SOURCE docs/boot-progress.json",
           1, DIM)
    c.text(W - M - width_of("UPDATED " + data["updated"], 1), FOOT_Y + 12,
           "UPDATED " + data["updated"], 1, DIM)
    return c


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--check", action="store_true", help="validate the JSON only")
    args = ap.parse_args()

    data = load()
    check(data)
    if args.check:
        print(f"docs/boot-progress.json: {len(data['layers'])} layers, "
              f"overall {float(data['overall']['value']):.1f}%, consistent")
        return 0

    canvas = render(data)
    canvas.to_png(OUT)
    blob = OUT.read_bytes()
    if blob[:8] != b"\x89PNG\r\n\x1a\n":
        raise SystemExit("writer produced a non-PNG")
    w, h = struct.unpack(">II", blob[16:24])
    if (w, h) != (W, H):
        raise SystemExit(f"PNG is {w}x{h}, canvas is {W}x{H}")
    print(f"wrote {OUT.relative_to(ROOT)} ({w}x{h}, {len(blob)} bytes, "
          f"{len(data['layers'])} layers, overall {float(data['overall']['value']):.1f}%)")
    return 0


if __name__ == "__main__":
    sys.exit(main())

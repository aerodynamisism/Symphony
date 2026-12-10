#!/usr/bin/env python3
"""Render docs/boot-progress.png from docs/boot-progress.json.

Run after any pass that changes a measured number (see AGENTS.md): edit the
JSON from observed evidence, then run this script. The image is never
hand-written.

The data is the JSON and only the JSON. The picture is 3200x1800 (16:9,
horizontal) and carries three things a newcomer needs in one view: what the
project is and what it targets (the project card), how far each layer has got
with the evidence and the gap for it (the layer rows), and exactly where the
boot stops and what to measure next.

Layout, from the Climax Scramble dashboard: a hero row with the overall figure,
the gates and the stop; a left column with the project facts and the
milestones; a right column with one row per layer; a footer with the next
measurement and the verified lines. The palette is sky blue on deep navy.

Every string is wrapped to its own column and the geometry is checked before
anything is drawn, so a bad edit fails here instead of producing a picture that
lies. The overall figure is recomputed from the layer rows and the script
refuses to draw when the JSON disagrees with them. The finished PNG is
re-opened and its IHDR size checked against the canvas.

The same data also fills the dashboard block inside README.md (between the
`<!-- dashboard:begin -->` and `<!-- dashboard:end -->` markers): the layer table,
the overall figure, the gates, the stop and the next measurement. The block carries
a hash of the JSON it was rendered from, so `scripts/check_pass_commit.py` (ctest
`pass_commit`) refuses a README whose table is older than the data. Edit the JSON,
never the table.

This is the one script in scripts/ that is not standard library only: it uses
Pillow and a system TrueType face (Liberation Sans, metric-compatible with
Arial, with DejaVu as the fallback) because the dashboard has to read as a
professional document. `python3 -m pip install Pillow` when it is missing.

  python3 scripts/progress_image.py            # --check, then render
  python3 scripts/progress_image.py --check    # validate the JSON only
"""
from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import struct
import sys
from pathlib import Path

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:  # pragma: no cover - the message is the point
    raise SystemExit("Pillow is required for the dashboard: python3 -m pip install Pillow")

ROOT = Path(__file__).resolve().parent.parent
DATA = ROOT / "docs" / "boot-progress.json"
OUT = ROOT / "docs" / "boot-progress.png"
README = ROOT / "README.md"
BRAND = ROOT / "symphonybranding.png"
README_BEGIN = "<!-- dashboard:begin -->"
README_END = "<!-- dashboard:end -->"

SS = 2                      # draw at twice the size, then downscale
OUT_W, OUT_H = 3200, 1800   # saved size, 16:9 horizontal
W, H = OUT_W * SS, OUT_H * SS
M = 64 * SS

# The wordmark's own colours (sampled from symphonybranding.png): red #db3c2a, blue #2973b1,
# pale blue #8ec1dc and white. The fills below are those hues lifted for contrast on the
# dark navy, so the dashboard reads as the same brand without copying the image's shading.
BG_TOP = (8, 17, 31)
BG_BOTTOM = (13, 36, 60)
CARD = (15, 33, 54)
CARD_ALT = (18, 41, 66)
EDGE = (42, 86, 124)
TRACK = (24, 48, 77)
TEXT = (247, 251, 255)
MUTED = (169, 199, 222)
DIM = (127, 163, 197)
BLUE = (74, 155, 214)
BLUE_PALE = (142, 193, 220)
WHITE_TONE = (237, 246, 255)
RED = (228, 73, 58)
GREY = (110, 140, 162)

FONT_DIRS = ("/usr/share/fonts/liberation",
             "/usr/share/fonts/TTF",
             "/usr/share/fonts/truetype/dejavu",
             "/usr/share/fonts/truetype/liberation",
             "/usr/share/fonts/noto",
             "/usr/share/fonts")
FONT_FILES = {
    False: ("LiberationSans-Regular.ttf", "DejaVuSans.ttf", "NotoSans-Regular.ttf"),
    True: ("LiberationSans-Bold.ttf", "DejaVuSans-Bold.ttf", "NotoSans-Bold.ttf"),
}

_FONTS: dict[tuple[int, bool], ImageFont.FreeTypeFont] = {}


def font(size: int, bold: bool = False) -> ImageFont.FreeTypeFont:
    """A real TrueType face at the logical size, scaled for the canvas."""
    key = (size, bold)
    if key in _FONTS:
        return _FONTS[key]
    for d in FONT_DIRS:
        for name in FONT_FILES[bold]:
            p = Path(d) / name
            if p.exists():
                f = ImageFont.truetype(str(p), size * SS)
                _FONTS[key] = f
                return f
    raise SystemExit("no TrueType font found in %s" % (FONT_DIRS,))


def tone(value: float) -> tuple[int, int, int]:
    """The wordmark's three colours carry the state: white done, blue in progress, red open."""
    if value >= 95:
        return WHITE_TONE
    if value >= 40:
        return BLUE
    if value > 0:
        return RED
    return GREY


def wrap(text: str, fnt: ImageFont.FreeTypeFont, max_px: int) -> list[str]:
    """Greedy wrap on spaces, measured with the real face."""
    space = fnt.getlength(" ")
    lines: list[str] = []
    cur = ""
    for word in text.split():
        cand = word if not cur else cur + " " + word
        if fnt.getlength(cand) <= max_px:
            cur = cand
            continue
        if cur:
            lines.append(cur)
            cur = word
        else:
            lines.append(word)
    if cur:
        lines.append(cur)
    del space
    return lines


def clipped(lines: list[str], limit: int) -> list[str]:
    if len(lines) <= limit:
        return lines
    keep = lines[:limit]
    last = keep[-1]
    while last and last[-1].isalnum():
        last = last[:-1]
    keep[-1] = last.rstrip(" ,;.") + " ..."
    return keep


def load() -> dict:
    data = json.loads(DATA.read_text(encoding="utf-8"))
    for key in ("title", "subtitle", "updated", "overall", "gates", "stop", "layers",
                "next_measurement", "verified", "phases", "project", "status"):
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
    project = data["project"]
    if not project.get("summary") or not project.get("facts"):
        raise SystemExit(f"{DATA}: project.summary and project.facts are required")
    status = data["status"]
    if not status.get("headline") or not status.get("summary") or not status.get("points"):
        raise SystemExit(f"{DATA}: status.headline, status.summary and status.points are required")
    if len(project["facts"]) > 6:
        raise SystemExit(f"{DATA}: the project card fits 6 facts")
    return data


def check(data: dict) -> None:
    """Everything that can be wrong with the JSON before a pixel is drawn."""
    if len(data["verified"]) > 3:
        raise SystemExit("the verified card fits 3 lines")
    if len(data["phases"]) > 6:
        raise SystemExit("the milestone list fits 6 entries")
    if len(wrap(data["stop"], font(24), 1180 * SS)) > 5:
        raise SystemExit("the stop note needs more than 5 lines")
    if len(wrap(data["next_measurement"], font(24), 1450 * SS)) > 2:
        raise SystemExit("the next measurement needs more than 2 lines")
    for line in data["verified"]:
        if len(wrap(line, font(21), 1470 * SS)) > 1:
            raise SystemExit(f"verified line too long: {line}")
    for fact in data["project"]["facts"]:
        if len(fact) != 2:
            raise SystemExit(f"a project fact is not a pair: {fact}")
        if len(wrap(fact[1], font(21), 640 * SS)) > 2:
            raise SystemExit(f"project fact too long: {fact[0]}")
    if len(wrap(data["project"]["summary"], font(22), 1010 * SS)) > 6:
        raise SystemExit("the project summary needs more than 6 lines")


def readme_block(data: dict) -> str:
    """The dashboard's data as the Markdown block that lives in README.md.

    Same source as the picture, so the page and the PNG cannot disagree: the
    status paragraph, the table rows, the overall figure, the gates, the stop
    and the next measurement all come from the JSON. Two comment stamps
    record the hash of the JSON and the hash of the block, which is how the
    pass-commit check spots a table that a data edit or a hand edit left behind.
    """
    value = float(data["overall"]["value"])
    gates = data["gates"]
    rows = ["| Layer | Coverage | Evidence | Gap |",
            "| --- | ---: | --- | --- |"]
    for layer in data["layers"]:
        cells = [layer["name"], f"{float(layer['value']):.0f}%", layer["detail"], layer["gap"]]
        rows.append("| " + " | ".join(str(c).replace("|", "\\|") for c in cells) + " |")
    bullets = ["- " + entry for entry in gates["list"]]
    status = data["status"]
    body = "\n".join([
        f"**{status['headline']}.** {status['summary']}",
        "",
        *[point + "\n" for point in status["points"]],
        "The dashboard below is the measured state. `docs/boot-progress.json` holds the data, and",
        "`scripts/progress_image.py` renders `docs/boot-progress.png` from it and writes this table",
        "from the same rows; the renderer refuses an overall figure that disagrees with them.",
        "",
        *rows,
        "",
        f"**Overall layer coverage: {value:.1f}%.** The mean of the {len(data['layers'])} rows above.",
        "It is not a playability figure. "
        f"**Gates met: {gates['met']} of {gates['of']}.**",
        "",
        *bullets,
        "",
        f"**Where it stops.** {data['stop']}",
        "",
        f"**Next measurement.** {data['next_measurement']}",
    ])
    # Two stamps: the source hash follows the JSON, the block hash catches a hand edit
    # to the table itself, so neither kind of drift can reach a pass commit.
    source = hashlib.sha256(DATA.read_bytes()).hexdigest()
    stamp = hashlib.sha256(body.encode("utf-8")).hexdigest()
    return "\n".join([
        "<!-- generated by scripts/progress_image.py from docs/boot-progress.json.",
        "     Do not edit this block: edit the JSON, then run the script. -->",
        f"<!-- source sha256 {source} -->",
        f"<!-- block sha256 {stamp} -->",
        "",
        body,
    ])


def readme_parts(text: str) -> tuple[str, str, str] | None:
    """The README split around its dashboard block, or None when it has no markers."""
    if README_BEGIN not in text or README_END not in text:
        return None
    head, rest = text.split(README_BEGIN, 1)
    body, tail = rest.split(README_END, 1)
    return head, body, tail


def readme_stale(data: dict) -> bool:
    """True when README.md's dashboard block is not what this JSON renders."""
    parts = readme_parts(README.read_text(encoding="utf-8"))
    if parts is None:
        raise SystemExit(f"{README}: no {README_BEGIN} / {README_END} markers")
    head, body, tail = parts
    return f"{head}{README_BEGIN}\n{readme_block(data)}\n{README_END}{tail}" != \
        README.read_text(encoding="utf-8")


def write_readme(data: dict) -> str:
    """Rewrite the dashboard block from the JSON. Returns 'wrote' or 'unchanged'."""
    text = README.read_text(encoding="utf-8")
    parts = readme_parts(text)
    if parts is None:
        raise SystemExit(f"{README}: no {README_BEGIN} / {README_END} markers")
    head, _, tail = parts
    fresh = f"{head}{README_BEGIN}\n{readme_block(data)}\n{README_END}{tail}"
    if fresh == text:
        return "unchanged"
    README.write_text(fresh, encoding="utf-8")
    return "wrote"


def rounded(draw: ImageDraw.ImageDraw, box, fill=CARD, edge=EDGE, radius=16, width=2) -> None:
    draw.rounded_rectangle(box, radius=radius * SS, fill=fill, outline=edge, width=width * SS)


def label(draw: ImageDraw.ImageDraw, x: int, y: int, text: str, colour=BLUE) -> None:
    draw.text((x, y), text.upper(), font=font(19, True), fill=colour)


def bar(draw: ImageDraw.ImageDraw, x: int, y: int, w: int, h: int, value: float,
        colour: tuple[int, int, int]) -> None:
    draw.rounded_rectangle([x, y, x + w, y + h], radius=(h // 2), fill=TRACK)
    fill = int(round(w * max(0.0, min(100.0, value)) / 100.0))
    if fill >= h:
        draw.rounded_rectangle([x, y, x + fill, y + h], radius=(h // 2), fill=colour)
    elif fill > 0:
        draw.rectangle([x, y, x + fill, y + h], fill=colour)


def background() -> Image.Image:
    im = Image.new("RGB", (1, H))
    px = im.load()
    for y in range(H):
        t = y / max(1, H - 1)
        px[0, y] = tuple(int(round(a + (b - a) * t)) for a, b in zip(BG_TOP, BG_BOTTOM))
    return im.resize((W, H), Image.BILINEAR)


def render(data: dict) -> Image.Image:
    img = background()
    d = ImageDraw.Draw(img)
    overall = data["overall"]
    value = float(overall["value"])

    # ---- header: the wordmark, then the one-line subtitle ----------------------
    logo_h = 170 * SS
    logo_w = 0
    if BRAND.exists():
        mark = Image.open(BRAND).convert("RGBA")
        logo_w = int(round(logo_h * mark.width / mark.height))
        mark = mark.resize((logo_w, logo_h), Image.LANCZOS)
        img.paste(mark, (M, 20 * SS), mark)
        d = ImageDraw.Draw(img)
    else:
        d.text((M, 48 * SS), data["title"], font=font(56, True), fill=TEXT)
    d.text((M + logo_w + (34 * SS if logo_w else 0), 106 * SS), data["subtitle"],
           font=font(24), fill=MUTED)
    right = OUT_W * SS - M
    up = f"UPDATED {data['updated']}"
    d.text((right, 52 * SS), up, font=font(21, True), fill=BLUE_PALE, anchor="ra")
    d.text((right, 82 * SS), "SOURCE docs/boot-progress.json",
           font=font(19), fill=DIM, anchor="ra")
    d.rectangle([M, 212 * SS, right, 214 * SS], fill=EDGE)

    # ---- hero: overall, gates, stop --------------------------------------------
    hero_y, hero_h = 232 * SS, 254 * SS
    a = [M, hero_y, M + 980 * SS, hero_y + hero_h]
    b = [M + 1004 * SS, hero_y, M + 1800 * SS, hero_y + hero_h]
    c = [M + 1824 * SS, hero_y, right, hero_y + hero_h]
    for box in (a, b, c):
        rounded(d, box)

    label(d, a[0] + 28 * SS, a[1] + 22 * SS, "overall layer coverage")
    d.text((a[0] + 24 * SS, a[1] + 52 * SS), f"{value:.1f}%", font=font(112, True),
           fill=BLUE)
    note = overall["note"]
    for i, line in enumerate(clipped(wrap(note, font(19), 900 * SS), 2)):
        d.text((a[0] + 30 * SS, a[1] + 190 * SS + i * 26 * SS), line, font=font(19), fill=DIM)

    gates = data["gates"]
    label(d, b[0] + 28 * SS, b[1] + 22 * SS, "gates")
    d.text((b[0] + 24 * SS, b[1] + 46 * SS), f"{gates['met']} / {gates['of']}",
           font=font(54, True), fill=RED if gates["met"] < gates["of"] else WHITE_TONE)
    gy = b[1] + 112 * SS
    for entry in gates["list"]:
        met = "(met)" in entry
        text = entry.replace(" (met)", "").replace("(met)", "").replace("(not met)", "")
        text = text.replace("(not met)", "").strip()
        d.ellipse([b[0] + 30 * SS, gy + 6 * SS, b[0] + 42 * SS, gy + 18 * SS],
                  fill=WHITE_TONE if met else TRACK, outline=WHITE_TONE if met else DIM,
                  width=2 * SS)
        for i, line in enumerate(clipped(wrap(text, font(18), 690 * SS), 2)):
            d.text((b[0] + 54 * SS, gy + i * 22 * SS), line, font=font(18), fill=TEXT)
        gy += 44 * SS

    label(d, c[0] + 28 * SS, c[1] + 22 * SS, "where it stops", RED)
    for i, line in enumerate(clipped(wrap(data["stop"], font(22), 1190 * SS), 6)):
        d.text((c[0] + 28 * SS, c[1] + 56 * SS + i * 31 * SS), line, font=font(22), fill=TEXT)

    # ---- left column: the project ---------------------------------------------
    mid_y, mid_bottom = 506 * SS, 1470 * SS
    left = [M, mid_y, M + 1064 * SS, mid_bottom]
    rounded(d, left, fill=CARD)
    lx, lw = left[0] + 28 * SS, left[2] - left[0] - 56 * SS
    text_y = mid_y + 26 * SS
    title = data.get("project", {}).get("title", "the project")
    d.text((lx, text_y), title, font=font(30, True), fill=TEXT)
    text_y += 52 * SS
    for line in clipped(wrap(data["project"]["summary"], font(22), lw), 6):
        d.text((lx, text_y), line, font=font(22), fill=MUTED)
        text_y += 29 * SS
    text_y += 14 * SS
    d.rectangle([lx, text_y, lx + lw, text_y + SS], fill=EDGE)
    text_y += 18 * SS
    for name, body in data["project"]["facts"]:
        d.text((lx, text_y), name.upper(), font=font(18, True), fill=BLUE)
        text_y += 24 * SS
        for i, line in enumerate(clipped(wrap(body, font(21), lw), 2)):
            d.text((lx, text_y + i * 25 * SS), line, font=font(21), fill=TEXT)
        text_y += 52 * SS
    d.rectangle([lx, text_y, lx + lw, text_y + SS], fill=EDGE)
    text_y += 16 * SS
    d.text((lx, text_y), "MILESTONES", font=font(18, True), fill=BLUE)
    text_y += 26 * SS
    for phase in data["phases"]:
        state = str(phase["state"]).upper()
        colour = WHITE_TONE if state == "DONE" else (RED if "PROGRESS" in state else GREY)
        d.text((lx, text_y), phase["name"], font=font(20), fill=TEXT)
        d.text((lx + lw, text_y), f"{state} . {phase['value']}%", font=font(19, True),
               fill=colour, anchor="ra")
        text_y += 27 * SS

    # ---- right column: one row per layer --------------------------------------
    right_box = [M + 1096 * SS, mid_y, right, mid_bottom]
    d.text((right_box[0] + 4 * SS, mid_y + 4 * SS), "LAYERS", font=font(19, True), fill=BLUE)
    d.text((right_box[2] - 4 * SS, mid_y + 4 * SS), "VALUE, NOT PLAYABILITY",
           font=font(17), fill=DIM, anchor="ra")
    row_x = right_box[0]
    row_w = right_box[2] - row_x
    row_h = 101 * SS
    y = mid_y + 40 * SS
    for i, layer in enumerate(data["layers"]):
        lv = float(layer["value"])
        colour = tone(lv)
        rounded(d, [row_x, y, row_x + row_w, y + row_h - 6 * SS],
                fill=CARD_ALT if i % 2 else CARD, radius=12)
        d.text((row_x + 18 * SS, y + 10 * SS), layer["name"], font=font(25, True), fill=TEXT)
        d.text((row_x + row_w - 18 * SS, y + 10 * SS), f"{lv:.0f}%", font=font(28, True),
               fill=colour, anchor="ra")
        bar(d, row_x + 18 * SS, y + 44 * SS, row_w - 36 * SS, 9 * SS, lv, colour)
        # One line of evidence and one line of gap, each wrapped to the row's own width and
        # refused when it does not fit: a row that overflows used to be drawn straight over its
        # neighbours, which is how a 305-character detail reached the picture (2026-12-09 (bj)).
        det = wrap(layer["detail"], font(16), row_w - 36 * SS)
        gap = wrap("gap: " + layer["gap"], font(16), row_w - 36 * SS)
        if len(det) > 1 or len(gap) > 1:
            raise SystemExit(
                f"{DATA}: layer '{layer['name']}' needs {len(det)} detail line(s) and {len(gap)} "
                f"gap line(s); a row holds one of each - shorten the text, the long form belongs "
                f"in docs/BOOTLOG.md")
        d.text((row_x + 18 * SS, y + 60 * SS), det[0], font=font(16), fill=MUTED)
        d.text((row_x + 18 * SS, y + 80 * SS), gap[0], font=font(16), fill=DIM)
        y += row_h

    # ---- footer: next measurement and verified --------------------------------
    foot_y, foot_h = mid_bottom + 16 * SS, 224 * SS
    nxt = [M, foot_y, M + 1536 * SS, foot_y + foot_h]
    ver = [M + 1560 * SS, foot_y, right, foot_y + foot_h]
    for box in (nxt, ver):
        rounded(d, box)
    label(d, nxt[0] + 28 * SS, nxt[1] + 20 * SS, "next measurement")
    for i, line in enumerate(clipped(wrap(data["next_measurement"], font(24), 1450 * SS), 3)):
        d.text((nxt[0] + 28 * SS, nxt[1] + 56 * SS + i * 33 * SS), line, font=font(24), fill=TEXT)
    label(d, ver[0] + 28 * SS, ver[1] + 20 * SS, "verified", WHITE_TONE)
    for i, line in enumerate(data["verified"]):
        d.text((ver[0] + 28 * SS, ver[1] + 56 * SS + i * 31 * SS), "- " + line,
               font=font(21), fill=TEXT)

    stamp = datetime.date.today().isoformat()
    d.text((M, OUT_H * SS - 54 * SS),
           f"GENERATED {stamp} . scripts/progress_image.py . EVERY FIGURE COMES FROM "
           "docs/boot-progress.json AND THE RUN RECORDED IN docs/BOOTLOG.md",
           font=font(17), fill=DIM)
    d.text((right, OUT_H * SS - 54 * SS), "white = done . blue = in progress . red = open",
           font=font(17), fill=DIM, anchor="ra")
    return img


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--check", action="store_true", help="validate the JSON only")
    args = ap.parse_args()

    data = load()
    check(data)
    if args.check:
        if README.exists() and readme_stale(data):
            raise SystemExit(f"{README.relative_to(ROOT)}: the dashboard block is older than "
                             "docs/boot-progress.json; run python3 scripts/progress_image.py")
        print(f"docs/boot-progress.json: {len(data['layers'])} layers, "
              f"overall {float(data['overall']['value']):.1f}%, consistent")
        return 0

    canvas = render(data)
    canvas = canvas.resize((OUT_W, OUT_H), Image.LANCZOS)
    canvas.save(OUT, "PNG", optimize=True)
    blob = OUT.read_bytes()
    if blob[:8] != b"\x89PNG\r\n\x1a\n":
        raise SystemExit("writer produced a non-PNG")
    w, h = struct.unpack(">II", blob[16:24])
    if (w, h) != (OUT_W, OUT_H):
        raise SystemExit(f"PNG is {w}x{h}, canvas is {OUT_W}x{OUT_H}")
    print(f"wrote {OUT.relative_to(ROOT)} ({w}x{h}, {len(blob)} bytes, "
          f"{len(data['layers'])} layers, overall {float(data['overall']['value']):.1f}%)")
    print(f"README.md dashboard block: {write_readme(data)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

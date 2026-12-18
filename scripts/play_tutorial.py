#!/usr/bin/env python3
"""Live-control tutorial player.

Drives P2_PAD_CONTROL from captured frames: menu navigation, tutorial prompts,
aiming, firing, and the VICTORY/NEXT or TRY AGAIN/RETRY result screens.

Aiming uses the SUPER GUIDE dot line (the [aim] breakpoint at 0x2dd470 is only
valid for the first ball): the full-size guide dots are fitted with PCA, the
signed perpendicular error to the chosen orange peg steers the left stick, and
the stick is always moved to full deflection (partial deflection is inside the
game's dead zone) at the measured ~39.4 deg/s rate.  The guide line, not the
detected nozzle ball, is the pivot reference.  A shot fires only after the aim
has been stationary for one frame; a missed target is penalized so the next
shot picks another orange peg.  The result screen requires both the yellow
final-score plaque and the bottom button bars, so the celebration banners
(EXTREME FEVER, TOTAL POINTS) are not mistaken for it; VICTORY also has the
green checkmark in the first objective circle.  Cross advances VICTORY to the
next level or retries TRY AGAIN.

Environment: PLAY_TIMEOUT, PLAY_FLIP_EVERY, PLAY_FRAME_AFTER, PLAY_FRAME_DIR,
PLAY_LOG.
"""
import os, sys, time, glob, subprocess, shutil, math
from collections import deque
import numpy as np
from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if not os.path.isdir(os.path.join(ROOT, "Game")):
    ROOT = "/home/rylie/Documents/Symphony"
FRAME_DIR = os.environ.get("PLAY_FRAME_DIR", os.path.join(ROOT, "out/frames/play_tut"))
if not os.path.isabs(FRAME_DIR):
    FRAME_DIR = os.path.join(ROOT, FRAME_DIR)
CONTROL = "/tmp/play_control.txt"
LOG = os.environ.get("PLAY_LOG", os.path.join(ROOT, "work/logs/play_tut.log"))
if not os.path.isabs(LOG):
    LOG = os.path.join(ROOT, LOG)
SCALE = int(os.environ.get("PLAY_SCALE", "1"))
TIMEOUT = int(os.environ.get("PLAY_TIMEOUT", "480"))
# Hard caps so a stuck board or a noisy frame can never loop forever.
MAX_AIM_HOLDS = 24   # stick holds on one target before firing anyway
MAX_SHOTS = 25       # shots on one level before giving up
MAX_RETRIES = 2      # TRY AGAIN retries before giving up
MAX_REFIRES = 5      # Cross re-sends when a shot does not launch
STALL_SECONDS = 90   # no new frame for this long -> stop
PIVOT_X = 1114.0
PIVOT_Y = 67.0
# The guide dots lie on the ballistic parabola y = PIVOT_Y + m*u + A*u^2 with
# u = x - PIVOT_X, m = cot(alpha) and A = GUIDE_K / (2 sin^2(alpha)).  GUIDE_K
# was measured from long guide chains (median 0.0020, 0.0017-0.0025 over 99
# frames): the curvature is tiny, so fitting a free quadratic to 3-5 dots
# extrapolates wildly; fitting the single aim angle alpha with this fixed
# curvature is stable.
GUIDE_K = 0.0020
TOL = 2.0  # degrees; the aim moves in 3-degree steps
RATE_FALLBACK = 39.4  # deg/s of guest time, measured by the calibration hold

# Menu script: advance to the tutorial board. No Cross after 54000 ms: the pad
# HLE holds a scripted press until the guest reads it, and the last Cross was
# read in the aiming state and fired an unintended first shot.
BASE_MENU = [(0,0)]
MENU_END = 0

def menu_spec():
    return ",".join(f"{t*SCALE}:{m:x}" for t, m in BASE_MENU)

def ctl(lines):
    # One write for the whole sequence: the pad HLE ingests the file on each
    # guest read, and a read between a hold line and its release line anchors
    # the release to the later read, stretching the hold by the read gap.
    with open(CONTROL, "a") as f:
        f.write("\n".join(lines) + "\n")
        f.flush()

def newest_frame(last):
    fs = glob.glob(os.path.join(FRAME_DIR, "flip-*.png"))
    pairs = []
    for p in fs:
        try:
            pairs.append((int(os.path.basename(p)[5:-4]), p))
        except ValueError:
            continue
    if not pairs:
        return None, None
    pairs.sort()
    # The highest-numbered file may still be written; the one before it is done.
    if len(pairs) > 1:
        pairs = pairs[:-1]
    for n, p in reversed(pairs):
        if last is None or n > last:
            return n, p
    return None, None

def load(path):
    try:
        return np.asarray(Image.open(path).convert("RGB"))
    except Exception:
        return None

def components(mask, minarea=20):
    seen = np.zeros(mask.shape, bool)
    out = []
    ys, xs = np.nonzero(mask)
    for y, x in zip(ys, xs):
        if seen[y, x]:
            continue
        q = deque([(y, x)])
        seen[y, x] = True
        n = sx = sy = 0
        minx = maxx = x
        miny = maxy = y
        while q:
            cy, cx = q.popleft()
            n += 1
            sx += cx
            sy += cy
            minx = min(minx, cx); maxx = max(maxx, cx)
            miny = min(miny, cy); maxy = max(maxy, cy)
            for dy in (-1, 0, 1):
                for dx in (-1, 0, 1):
                    ny, nx = cy + dy, cx + dx
                    if 0 <= ny < mask.shape[0] and 0 <= nx < mask.shape[1] and mask[ny, nx] and not seen[ny, nx]:
                        seen[ny, nx] = True
                        q.append((ny, nx))
        if n >= minarea:
            out.append((n, sx / n, sy / n, minx, miny, maxx, maxy))
    return out

def orange_mask(im):
    R = im[:, :, 0].astype(np.int16)
    G = im[:, :, 1].astype(np.int16)
    B = im[:, :, 2].astype(np.int16)
    om = (R > 170) & (G > 50) & (G < 180) & (B < 110) & ((R - G) > 50) & ((R - B) > 90)
    om[:110, :] = False; om[940:, :] = False; om[:, :540] = False; om[:, 1700:] = False
    om[:260, 850:1400] = False
    return om

def blue_mask(im):
    R = im[:, :, 0].astype(np.int16)
    G = im[:, :, 1].astype(np.int16)
    B = im[:, :, 2].astype(np.int16)
    bm = (B > 190) & (R < 90) & (G > 60) & (G < 150) & ((B - R) > 120) & ((B - G) > 80)
    bm[:110, :] = False; bm[940:, :] = False; bm[:, :540] = False; bm[:, 1700:] = False
    bm[:260, 850:1400] = False
    return bm

def _fit_quad(u, v):
    """Robust v = a*u^2 + b*u + c through the guide-dot set.  Brute-force
    RANSAC over triples picks the parabola with the most inliers (the dot set
    can hold a stray HUD speck), then least squares refits the inliers.  The
    guide dots are samples of the predicted ballistic path, which is curved by
    gravity: a straight-line fit misses the peg row by ~160 px at long range."""
    n = len(u)
    if n < 3:
        return None
    # The guide is now fitted on the pixel cloud of dots and short chains
    # (hundreds of samples).  Search triples on an evenly spaced subset and
    # score each candidate against the full cloud.
    if n > 24:
        idx = np.linspace(0, n - 1, 24).astype(int)
        u = u[idx]; v = v[idx]
        n = len(u)
    best = None
    for i in range(n):
        for j in range(i + 1, n):
            for k in range(j + 1, n):
                us = [u[i], u[j], u[k]]; vs = [v[i], v[j], v[k]]
                if max(us) - min(us) < 20:
                    continue
                A = np.array([[x * x, x, 1.0] for x in us])
                if abs(np.linalg.det(A)) < 1e-6:
                    continue
                try:
                    c = np.linalg.solve(A, np.array(vs))
                except np.linalg.LinAlgError:
                    continue
                pred = c[0] * u * u + c[1] * u + c[2]
                inl = np.abs(pred - v) < 2.5
                cnt = int(inl.sum())
                if best is None or cnt > best[0]:
                    best = (cnt, inl)
    if best is None or best[0] < 3:
        return None
    inl = best[1]
    A = np.vstack([u[inl] ** 2, u[inl], np.ones(int(inl.sum()))]).T
    c, _, _, _ = np.linalg.lstsq(A, v[inl], rcond=None)
    return tuple(float(x) for x in c)

def guide_line(im):
    """Detect the SUPER GUIDE dots (aim preview) and fit the predicted
    trajectory.  Returns (mean_point, unit_tangent, ndots, model) or None.
    model is ('x_of_y', (a, b, c)) or ('y_of_x', (a, b, c)): the quadratic
    path of the guide dots in the frame.  The direction is oriented away from
    the launcher pivot (d[0] > 0 means the right side).

    Dots over the dark board are deep blue (B>200, G<180); over the bright
    sky they are additive pale cyan.  Blue rail/peg glow is (158,220,247);
    only the pale guide colour (126,242,255) meets the cyan test."""
    R = im[:, :, 0].astype(np.int16)
    G = im[:, :, 1].astype(np.int16)
    B = im[:, :, 2].astype(np.int16)
    m_blue = (B > 200) & (R > 85) & (G < 180) & ((B - R) > 25) & ((B - G) > 50)
    m_cyan = (B > 245) & (G > 232) & (R > 85) & (R < 145) & ((G - R) > 90)
    m = m_blue | m_cyan
    # Keep the x cut at 540/1700: the side HUD panels hold bright blue
    # crystals that looked like 4-dot guide lines when the cut was wider.
    # Near-horizontal aims at the top corners run through y 85-150, so cut
    # at y 80, exclude the guide wheel box, and cut the top-right crystal box.
    m[:110, :] = False; m[920:, :] = False; m[:, :540] = False; m[:, 1700:] = False
    pts = []
    for n, x, y, x0, y0, x1, y1 in components(m, 8):
        w = x1 - x0 + 1; h = y1 - y0 + 1
        if 200 <= n <= 500 and 18 <= w <= 28 and 18 <= h <= 28:
            pts.append((x, y))
    if len(pts) < 3:
        return None
    P = np.array(pts, float)
    span = P.max(axis=0) - P.min(axis=0)
    if span[0] < 25 and span[1] < 25:
        return None
    mean = P.mean(axis=0)
    C = np.cov(P.T)
    w, v = np.linalg.eigh(C)
    d = v[:, int(np.argmax(w))]
    if (mean[0] - PIVOT_X) * d[0] + (mean[1] - PIVOT_Y) * d[1] < 0:
        d = -d
    if abs(d[0]) > abs(d[1]) * 0.9:
        coef = _fit_quad(P[:, 0], P[:, 1])
        model = ("y_of_x", coef) if coef is not None else None
    else:
        coef = _fit_quad(P[:, 1], P[:, 0])
        model = ("x_of_y", coef) if coef is not None else None
    if model is not None and len(pts) > 3:
        kind, c = model
        if kind == "x_of_y":
            pred = c[0] * P[:, 1] ** 2 + c[1] * P[:, 1] + c[2]
            inl = np.abs(pred - P[:, 0]) < 3.5
        else:
            pred = c[0] * P[:, 0] ** 2 + c[1] * P[:, 0] + c[2]
            inl = np.abs(pred - P[:, 1]) < 3.5
        if 3 <= int(inl.sum()) < len(pts):
            Q = P[inl]
            mean = Q.mean(axis=0)
            C = np.cov(Q.T)
            w, v = np.linalg.eigh(C)
            d = v[:, int(np.argmax(w))]
            if (mean[0] - PIVOT_X) * d[0] + (mean[1] - PIVOT_Y) * d[1] < 0:
                d = -d
            if abs(d[0]) > abs(d[1]) * 0.9:
                coef = _fit_quad(Q[:, 0], Q[:, 1])
                model = ("y_of_x", coef) if coef is not None else None
            else:
                coef = _fit_quad(Q[:, 1], Q[:, 0])
                model = ("x_of_y", coef) if coef is not None else None
            pts = Q
    return mean, d, len(pts), model

def trajectory_error(gd, pt):
    """Signed steering error of a screen point against the guide trajectory,
    in pixels: positive means the trajectory must move right (hold right)."""
    mean, d, cnt, model = gd
    tx, ty = pt
    if model is not None:
        kind, c = model
        side = 1.0 if d[0] >= 0 else -1.0
        tside = 1.0 if tx >= PIVOT_X else -1.0
        if tside != side:
            # The aim points to the other side of the launcher from the
            # target: steer across the pivot by the angle difference.
            tdeg = math.degrees(math.atan2(tx - PIVOT_X, ty - PIVOT_Y))
            gdeg = math.degrees(math.atan2(d[0], d[1]))
            return (tdeg - gdeg) * 7.0
        if kind == "x_of_y":
            xp = c[0] * ty * ty + c[1] * ty + c[2]
            return tx - xp
        # y_of_x: a trajectory that passes above the point (smaller y) needs
        # the aim raised toward the side wall for that side.
        yp = c[0] * tx * tx + c[1] * tx + c[2]
        return (yp - ty) * side
    # Fallback: straight tangent line through the dot centroid.
    return d[1] * (tx - mean[0]) - d[0] * (ty - mean[1])

def detect_pegs(im, kind):
    """Find pegs by shape and colour, independent of the board's peg layout.

    The tutorial's first board lays its pegs on a hex grid, but the second
    board places them along curved rails, so a fixed grid misses most pegs.
    A peg is a circular disc of one colour: orange pegs have a dark red ring
    around a dark red centre (216,44,0), blue pegs a dark blue centre
    (74,134,239).  The rails use the same hues but brighter centres
    (255,147,46 and 79,196,255), so the centre colour separates them.  Two
    fragments of one peg (a ring split by its emblem) are merged when their
    centroids are within 20 px."""
    R = im[:, :, 0].astype(np.int16)
    G = im[:, :, 1].astype(np.int16)
    B = im[:, :, 2].astype(np.int16)
    if kind == "orange":
        m = (R > 160) & (G < 110) & (B < 70) & ((R - G) > 110) & ((R - B) > 130)
    else:
        m = (B > 190) & (R < 110) & (G > 90) & (G < 180) & ((B - G) > 50) & ((B - R) > 110)
    # Pegs can sit in the top band of the board (y ~ 180-270); the old y<270
    # cut hid those orange pegs and the controller stalled with 0 detected.
    # Only the central launcher wheel/sign (x 850-1400, y < 260) is masked out.
    m[:110, :] = False; m[940:, :] = False; m[:, :540] = False; m[:, 1700:] = False
    m[:260, 850:1400] = False
    cs = [(n, x, y, x0, y0, x1, y1) for n, x, y, x0, y0, x1, y1 in components(m, 40) if n >= 60]
    used = [False] * len(cs)
    out = []
    for i in range(len(cs)):
        if used[i]:
            continue
        group = []
        q = [i]
        used[i] = True
        while q:
            j = q.pop()
            group.append(cs[j])
            gx, gy = cs[j][1], cs[j][2]
            for k, d in enumerate(cs):
                if not used[k] and math.hypot(d[1] - gx, d[2] - gy) < 20:
                    used[k] = True
                    q.append(k)
        n = sum(c[0] for c in group)
        x0 = min(c[3] for c in group); y0 = min(c[4] for c in group)
        x1 = max(c[5] for c in group); y1 = max(c[6] for c in group)
        w = x1 - x0 + 1; h = y1 - y0 + 1
        if w < 14 or h < 14 or w > 48 or h > 48 or n < 90:
            continue
        if w / h < 0.72 or w / h > 1.4:
            continue
        cx = (x0 + x1) / 2.0; cy = (y0 + y1) / 2.0
        ix, iy = int(cx), int(cy)
        reg = im[iy - 3:iy + 4, ix - 3:ix + 4].reshape(-1, 3).mean(axis=0)
        if kind == "orange":
            if not (reg[0] > 150 and reg[1] < 100 and reg[2] < 70):
                continue
        else:
            if not (reg[2] > 190 and reg[1] < 180 and reg[0] < 110):
                continue
        out.append((int(round(cx / 2.0)) * 2, int(round(cy / 2.0)) * 2))
    return out

def grid_pegs(im, om, bm):
    return detect_pegs(im, "orange"), detect_pegs(im, "blue")

def track_pegs(state, kind, dets):
    """Keep a peg list stable across frames.  A detection that flickers for a
    frame or two stays at its averaged position; a peg that disappears (hit)
    is dropped after 3 frames."""
    pegs = state.get(kind, [])
    used = [False] * len(pegs)
    for x, y in dets:
        best = None
        for i, p in enumerate(pegs):
            if used[i]:
                continue
            d = math.hypot(p[0] - x, p[1] - y)
            if d < 16 and (best is None or d < best[0]):
                best = (d, i)
        if best is not None:
            p = pegs[best[1]]
            used[best[1]] = True
            p[0] = int(round((0.7 * p[0] + 0.3 * x) / 2.0)) * 2
            p[1] = int(round((0.7 * p[1] + 0.3 * y) / 2.0)) * 2
            p[2] = 0
        else:
            pegs.append([x, y, 0])
            used.append(True)
    out = []
    keep = []
    for i, p in enumerate(pegs):
        if used[i]:
            out.append((p[0], p[1]))
            keep.append(p)
        elif p[2] < 2:
            p[2] += 1
            out.append((p[0], p[1]))
            keep.append(p)
    state[kind] = keep
    return out

def gamepad_overlay(im):
    reg = im[620:1000, 240:620]
    dark = ((reg[:, :, 0] < 55) & (reg[:, :, 1] < 55) & (reg[:, :, 2] < 55)).mean()
    white = ((reg[:, :, 0] > 200) & (reg[:, :, 1] > 200) & (reg[:, :, 2] > 200)).mean()
    return 0.10 < float(dark) < 0.35 and float(white) > 0.005

def yellow_frac(im, x0, x1, y0, y1):
    reg = im[y0:y1, x0:x1]
    R = reg[:, :, 0].astype(np.int16)
    G = reg[:, :, 1].astype(np.int16)
    B = reg[:, :, 2].astype(np.int16)
    return float(((R > 170) & (G > 120) & (B < 100) & ((R - B) > 90)).mean())

def store_selected(im):
    return yellow_frac(im, 960, 1420, 510, 650) > 0.05

def main_menu_sel(im):
    best, bestv = None, 0.0
    for name, y0, y1 in (("single", 250, 380), ("multi", 380, 500), ("store", 510, 650)):
        v = yellow_frac(im, 960, 1420, y0, y1)
        if v > bestv:
            best, bestv = name, v
    return best if bestv > 0.05 else None

def multiplayer_sub(im):
    reg = im[980:1060, 40:220]
    R = reg[:, :, 0].astype(np.int16)
    G = reg[:, :, 1].astype(np.int16)
    B = reg[:, :, 2].astype(np.int16)
    red = ((R > 140) & (G < 80) & (B < 80)).mean()
    return float(red) > 0.06

def bottom_buttons(im):
    # The result screens (VICTORY, TRY AGAIN) have two blue button bars at the
    # bottom; the celebration banners and the board do not.
    reg = im[925:1005, 1210:1550]
    R = reg[:, :, 0].astype(np.int16)
    G = reg[:, :, 1].astype(np.int16)
    B = reg[:, :, 2].astype(np.int16)
    blue = ((B > 150) & ((B - R) > 40) & (G > 70)).mean()
    return float(blue) > 0.30

def result_screen(im):
    # The celebration banners (EXTREME FEVER, TOTAL POINTS) have a gold banner
    # but no bottom buttons. The result screens have the yellow plaque and the
    # two blue button bars at the bottom.
    if yellow_frac(im, 870, 1380, 280, 450) <= 0.15:
        return False
    return bottom_buttons(im)

def victory_screen(im):
    # Both result screens have the yellow final-score plaque. The VICTORY
    # screen also has a dark-green checkmark in the first progress circle.
    if not result_screen(im):
        return False
    reg = im[815:880, 570:640]
    R = reg[:, :, 0].astype(np.int16)
    G = reg[:, :, 1].astype(np.int16)
    B = reg[:, :, 2].astype(np.int16)
    check = ((G > 90) & (G < 190) & (R < 90) & (B < 110) & ((G - R) > 50)).mean()
    return float(check) > 0.05

def prompt_bubble(im):
    reg = im[380:700, 700:1350]
    R = reg[:, :, 0].astype(np.int16)
    G = reg[:, :, 1].astype(np.int16)
    B = reg[:, :, 2].astype(np.int16)
    cyan = ((R > 150) & (R < 235) & (G > 200) & (B > 210) & ((B - R) > 10)).mean()
    return float(cyan) > 0.5

WALL_L = 548.0
WALL_R = 1690.0

def rail_mask(im):
    """Pixel mask of the solid rail blocks (bright blue 79,196,255 and bright
    orange 255,147,46 centres).  The peg centres are darker (74,134,239 and
    216,44,0), so the rails separate from the pegs by centre colour.  The top
    wheel/launcher UI is excluded (y < 260)."""
    R = im[:, :, 0].astype(np.int16)
    G = im[:, :, 1].astype(np.int16)
    B = im[:, :, 2].astype(np.int16)
    m = (np.abs(R - 79) < 35) & (np.abs(G - 196) < 40) & (np.abs(B - 255) < 35)
    m |= (np.abs(R - 255) < 30) & (np.abs(G - 147) < 35) & (np.abs(B - 46) < 45)
    m[:260, :] = False
    m[700:, :] = False
    # Peg highlights, guide-dot glow on a peg and the launcher nozzle can
    # match the rail colours for a frame or two.  Real rail blocks are solid
    # pieces tens of pixels wide, so keep only connected components with at
    # least 150 pixels; this stops the target choice from flipping per frame.
    seen = np.zeros_like(m, dtype=bool)
    out = np.zeros_like(m, dtype=bool)
    ys, xs = np.nonzero(m)
    for y0, x0 in zip(ys.tolist(), xs.tolist()):
        if seen[y0, x0]:
            continue
        stack = [(y0, x0)]
        seen[y0, x0] = True
        comp = []
        while stack:
            cy, cx = stack.pop()
            comp.append((cy, cx))
            for dy, dx in ((1, 0), (-1, 0), (0, 1), (0, -1)):
                ny, nx = cy + dy, cx + dx
                if 0 <= ny < m.shape[0] and 0 <= nx < m.shape[1] and m[ny, nx] and not seen[ny, nx]:
                    seen[ny, nx] = True
                    stack.append((ny, nx))
        if len(comp) >= 150:
            for cy, cx in comp:
                out[cy, cx] = True
    return out

def ray_blocked(rail, pt, org=(PIVOT_X, PIVOT_Y)):
    """True when the straight ray from the launcher wheel to a point crosses a
    rail block.  Used to reject pocket pegs as ricochet targets."""
    H, W = rail.shape
    for i in range(1, 200):
        t = i / 200.0
        x = int(org[0] + (pt[0] - org[0]) * t)
        y = int(org[1] + (pt[1] - org[1]) * t)
        if 0 <= y < H and 0 <= x < W and rail[y, x]:
            return True
    return False

def aim_point(peg, misses, orange=None, blue=None, im=None):
    """Return the screen point whose guide trajectory should be aimed at.

    A peg hidden behind the rails cannot be hit by a direct line from the
    launcher: the ball hits the rail blocks first (level 2's last orange pegs
    sit under the left and right rails).  After two direct misses, try
    reachable points that can deflect the ball into the pocket: the unblocked
    blue pegs nearest the orange peg (hitting one beside the peg can bounce
    the ball into it), then points inside the open center gap so the ball
    drops into the lower bowl and ricochets."""
    m = misses.get(peg, 0) if misses else 0
    if m < 2:
        return peg, "direct"
    px, py = peg
    rail = rail_mask(im) if im is not None else None
    cands = []
    for bx, by in sorted(blue or [], key=lambda q: math.hypot(q[0] - px, q[1] - py)):
        if math.hypot(bx - px, by - py) > 260:
            continue
        if rail is not None and ray_blocked(rail, (bx, by)):
            continue
        cands.append(((bx, by), "blue"))
    # Open center gap between the two rails; the ball drops into the lower
    # bowl and can ricochet sideways into either pocket.  Mirror the order for
    # the side the peg is on.
    gap = [(1040, 470), (1180, 470), (1114, 500), (980, 520), (1250, 520),
           (1114, 560), (1040, 560), (1180, 560)]
    if px > PIVOT_X:
        gap = [(2 * PIVOT_X - gx, gy) for gx, gy in gap]
    cands += [(g, "gap") for g in gap]
    (vx, vy), label = cands[(m - 2) % len(cands)]
    ang = math.degrees(math.atan2(vx - PIVOT_X, vy - PIVOT_Y))
    if abs(ang) > 100.0:
        lim = 100.0 if ang > 0 else -100.0
        vx = PIVOT_X + math.tan(math.radians(lim)) * (vy - PIVOT_Y)
    return (vx, vy), label


def choose_target(orange, blue, px, py, limit_deg, misses=None, prefer=None, rail=None, side=None):
    allp = orange + blue
    best = None
    cands = orange
    if side is not None:
        # The aim is already on one side of the launcher: scoring a peg on
        # that side avoids a slow swing across the pivot (which took 47 s
        # with a noisy guide, work/logs/px_final_controller.log flip 1980).
        same = [p for p in orange if (p[0] >= px) == (side > 0)]
        if same:
            cands = same
    for (ox, oy) in cands:
        ang = math.degrees(math.atan2(ox - px, oy - py))
        dist = math.hypot(ox - px, oy - py)
        nb = sum(1 for (qx, qy) in orange if (qx, qy) != (ox, oy) and math.hypot(qx - ox, qy - oy) < 90)
        pen = 70 * (misses.get((ox, oy), 0) if misses else 0)
        rail_hit = rail is not None and ray_blocked(rail, (ox, oy))
        if rail_hit:
            pen += 200  # prefer reachable orange pegs over rail-shielded ones
        if oy < 170:
            # A peg in the top strip (e.g. (576,126) on level 2) needs the
            # guide along the top bar, which the dot filter cannot see; the
            # aim then caps at ~130 px off (px_final flip 5640).  Prefer
            # other pegs while any remain.
            pen += 400
        if abs(ang) > limit_deg:
            side = 1 if ang > 0 else -1
            score = 5 + nb * 3 - dist / 200 - pen
            cand = (score, side * limit_deg, (ox, oy), "bank")
        else:
            nearest = None
            for (qx, qy) in allp:
                if (qx, qy) == (ox, oy):
                    continue
                qang = math.degrees(math.atan2(qx - px, qy - py))
                qdist = math.hypot(qx - px, qy - py)
                if qdist < dist and abs(qang - ang) < math.degrees(math.atan2(20, qdist)):
                    if nearest is None or qdist < nearest[0]:
                        nearest = (qdist, (qx, qy))
            clear = nearest is None
            score = (100 if clear else 15) + nb * 8 - dist / 20 - pen
            if prefer is not None and abs(ox - prefer[0]) <= 8 and abs(oy - prefer[1]) <= 8:
                score += 150  # sticky target: do not flip between pegs on detection noise
            cand = (score, ang, (ox, oy), "clear" if clear else "blocked")
        if best is None or cand[0] > best[0]:
            best = cand
    if best is None:
        return 0.0, None, "none"
    return max(-limit_deg, min(limit_deg, best[1])), best[2], best[3]

def read_aim(logpath, offset):
    try:
        with open(logpath, "rb") as f:
            f.seek(offset)
            data = f.read()
            offset = f.tell()
    except FileNotFoundError:
        return None, None, offset
    aim = None
    hit = None
    for line in data.decode("utf-8", "ignore").splitlines():
        if "[aim] deg=" in line:
            try:
                aim = float(line.split("deg=")[1].split()[0])
                hit = int(line.split("hit=")[1].split()[0])
            except Exception:
                pass
    return aim, hit, offset

def hud_counts(path):
    """Return (score_text, ball_crop_path) for later frame analysis."""
    return None

def main():
    shutil.rmtree(FRAME_DIR, ignore_errors=True)
    os.makedirs(FRAME_DIR, exist_ok=True)
    open(CONTROL, "w").close()
    env = dict(os.environ)
    env.update({
        "P2_GPU_BACKEND": "1", "P2_GPU_COMPOSE": "0",
        "P2_FLIP_EVERY": os.environ.get("PLAY_FLIP_EVERY", "4"), "P2_FRAME_AFTER": os.environ.get("PLAY_FRAME_AFTER", "0"),
        "P2_FRAME_DIR": FRAME_DIR, "P2_PAD_SCRIPT": menu_spec(),
        "P2_PAD_CONTROL": CONTROL, "P2_PAD_SCRIPT_ONLY": "1",
        "P2_BREAK_GUEST": "0x2dd470", "P2_BREAK_HIT_CAP": "100000",
        "P2_BREAK_COMPACT": "1", "P2_BREAK_AIM": "1",
    })
    log = open(LOG, "w")
    cmd = [os.path.join(ROOT, "build/src/p2boot"), "Game/CUSA00743", "--timeout", str(TIMEOUT)]
    p = subprocess.Popen(cmd, cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT)
    last = None
    t0 = time.time()
    start_at = MENU_END * SCALE / 1000.0 + 2.0
    phase = "menus"
    action_flip = -1
    hold_until = 0.0
    last_tap = 0.0
    sent_tutorial_hold = False
    fire_time = 0.0
    fire_flip = -1
    aim = None
    hit = None
    log_off = 0
    rate = None
    rate_test_start = None
    rate_test_at = 0.0
    shots = 0
    last_target = None
    aim_attempts = 0
    pre_counts = None
    flight_probe_aim = None
    flight_probe_time = 0.0
    flight_probe_dir = None
    flight_probe_done = False
    guide_mode = False
    shot_absent = False
    last_fire_time = 0.0
    victory_seen = 0.0
    victory_pressed = False
    result_win = False
    peg_track = {}
    rail_cache = None
    misses = {}
    fired_target = None
    settled_ex = None
    prev_ex = None
    err_hist = []
    rate_fails = 0
    no_guide_since = None
    no_orange_since = None
    last_err = None
    hold_dir = 1
    last_hold_dur = 0
    last_action_time = 0.0
    big_gap_until = 0.0
    absent_nudges = 0
    win_started = 0.0
    retries = 0
    refires = 0
    stop_reason = None
    last_frame_time = t0
    try:
        while time.time() - t0 < TIMEOUT + 10:
            if p.poll() is not None:
                print("p2boot exited", p.returncode, flush=True)
                break
            n, path = newest_frame(last)
            if n is None:
                if time.time() - last_frame_time > STALL_SECONDS:
                    stop_reason = f"no new frame for {STALL_SECONDS}s"
                    print(f"controller stop: {stop_reason}", flush=True)
                    break
                time.sleep(0.01)
                continue
            im = load(path)
            if im is None:
                time.sleep(0.05)
                continue
            last = n
            now = time.time()
            last_frame_time = now
            new_aim, new_hit, log_off = read_aim(LOG, log_off)
            if new_aim is not None:
                aim = new_aim
            hit = new_hit
            gp = gamepad_overlay(im)
            prompt = prompt_bubble(im)
            om = orange_mask(im)
            opx = int(om.sum())
            # Level 2's orange rail blocks push the orange mask to ~29,000 px;
            # the old 20,000 cap left orange/blue empty in tutorial phase and
            # stalled the board-ready check.
            if 300 < opx < 60000 or phase in ("aim", "flight", "win", "dismiss"):
                raw_orange, raw_blue = grid_pegs(im, om, blue_mask(im))
                orange = track_pegs(peg_track, "orange", raw_orange)
                blue = track_pegs(peg_track, "blue", raw_blue)
            else:
                orange, blue = [], []
            if phase == "menus":
                if gp or (aim is not None and len(orange) >= 5 and len(blue) >= 5):
                    print(f"flip {n}: board/menu-ready gp={gp} prompt={prompt} aim={aim} pegs={len(orange)}/{len(blue)} ({now-t0:.1f}s) -> tutorial", flush=True)
                    phase = "tutorial"
                    action_flip = n
                    continue
                if prompt:
                    if now - last_tap > 0.6:
                        print(f"flip {n}: menu prompt -> Cross ({now-t0:.1f}s)", flush=True)
                        ctl(["+0:4000", "+300:0"])
                        last_tap = now
                    continue
                if multiplayer_sub(im):
                    if now - last_tap > 1.5:
                        print(f"flip {n}: multiplayer submenu -> Circle back ({now-t0:.1f}s)", flush=True)
                        ctl(["+0:2000", "+300:0"])
                        last_tap = now
                    continue
                sel = main_menu_sel(im)
                if sel == "store":
                    if now - last_tap > 1.6:
                        print(f"flip {n}: main menu (STORE) -> Up Up Cross ({now-t0:.1f}s)", flush=True)
                        ctl(["+0:10", "+250:0", "+400:10", "+650:0", "+800:4000", "+1100:0"])
                        last_tap = now + 0.5
                    continue
                if sel == "multi":
                    if now - last_tap > 1.6:
                        print(f"flip {n}: main menu (MULTIPLAYER) -> Up Cross ({now-t0:.1f}s)", flush=True)
                        ctl(["+0:10", "+250:0", "+400:4000", "+700:0"])
                        last_tap = now + 0.5
                    continue
                if sel == "single":
                    if now - last_tap > 1.6:
                        print(f"flip {n}: main menu (SINGLE PLAYER) -> Cross ({now-t0:.1f}s)", flush=True)
                        ctl(["+0:4000", "+300:0"])
                        last_tap = now + 0.5
                    continue
                if now - last_tap > 1.5:
                    if n % 60 == 0 or last_tap == 0.0:
                        print(f"flip {n}: menus tap Cross ({now-t0:.1f}s) gp={gp} pegs={len(orange)}/{len(blue)}", flush=True)
                    ctl(["+0:4000", "+300:0"])
                    last_tap = now
                continue
            if phase == "tutorial":
                if n <= action_flip + 2 or now < hold_until:
                    continue
                if prompt and not bottom_buttons(im):
                    print(f"flip {n}: tutorial prompt bubble -> Cross", flush=True)
                    ctl(["+0:4000", "+150:0"])
                    action_flip = n; hold_until = now + 0.35
                    continue
                if gp:
                    # "AIM WITH THE LEFT STICK" panel: the OK button accepts
                    # only when the stick is moved left while Cross is held.
                    # A short left nudge then Cross later left the panel up
                    # and the run stuck in flight (work/logs/px_final_controller.log
                    # flip 900, frame flip-3540.png).
                    print(f"flip {n}: AIM overlay -> left+Cross", flush=True)
                    ctl(["+0:0:0:128", "+80:4000:0:128", "+330:0"])
                    sent_tutorial_hold = True
                    action_flip = n; hold_until = now + 1.0
                    continue
                if aim is None and not gp:
                    # Still in the front-end menus (the board has not loaded yet).
                    store = store_selected(im)
                    if store:
                        if now - last_tap > 1.6:
                            print(f"flip {n}: main menu (STORE selected) -> Up Up Cross ({now-t0:.1f}s)", flush=True)
                            ctl(["+0:10", "+130:0", "+260:10", "+390:0", "+520:4000", "+650:0"])
                            last_tap = now + 0.5
                        continue
                    if now - last_tap > 1.5:
                        print(f"flip {n}: menus tap Cross ({now-t0:.1f}s) pegs={len(orange)}/{len(blue)}", flush=True)
                        ctl(["+0:4000", "+120:0"])
                        last_tap = now
                    continue
                # The [aim] breakpoint stops updating after the first level,
                # so do not require it here (it stalled level 2 silently);
                # the aim phase uses the guide dots only.
                if not gp and len(orange) >= 5 and (len(blue) >= 15 or guide_line(im) is not None):
                    print(f"flip {n}: tutorial board ready aim={aim} pegs={len(orange)}/{len(blue)} -> aim", flush=True)
                    sent_tutorial_hold = False
                    # Cache the rail mask before any aim glow: the guide line
                    # lights up pegs in rail colours, which made the target
                    # choice flip between pegs mid-aim.
                    rail_cache = rail_mask(im)
                    phase = "aim"
                    # The guide is hidden until the stick moves, and the old
                    # [aim] breakpoint is stale after level 1; start in guide
                    # mode so a missing guide is handled by the nudge below
                    # instead of the stale-angle path (px_test flip 3168).
                    guide_mode = True
                    no_guide_since = None
                    action_flip = n
                    continue
                continue
            if phase in ("aim", "flight", "win", "dismiss"):
                # The result screen fades in: its bottom buttons appear before the
                # yellow plaque and the checkmark. Treat any frame with the result
                # buttons as a result screen (not a board) and wait for the plaque
                # before pressing Cross, so the VICTORY score/checkmark is captured
                # and no ball is fired at the result UI.
                # Require the yellow score plaque with the buttons: the
                # BUCKET POINTS bonus animation also shows blue bars near the
                # bottom, and treating it as a result screen set victory_seen,
                # then dismissed without pressing Cross and stalled the run.
                if result_screen(im):
                    is_win = victory_screen(im)
                    label = "VICTORY" if is_win else "TRY AGAIN"
                    if not victory_seen:
                        victory_seen = now
                        result_win = is_win
                        if fired_target is not None:
                            if fired_target in orange:
                                misses[fired_target] = misses.get(fired_target, 0) + 1
                                print(f"flip {n}: target {fired_target} missed (count {misses[fired_target]})", flush=True)
                            else:
                                misses.pop(fired_target, None)
                            fired_target = None
                        print(f"flip {n}: {label} screen fading in ({now-t0:.1f}s) -> wait then Cross {'NEXT' if is_win else 'RETRY'}", flush=True)
                    if now - victory_seen > 1.2:
                        result_win = victory_screen(im)
                    if not victory_pressed and now - victory_seen > 1.5 and result_screen(im):
                        rl = "VICTORY" if result_win else "TRY AGAIN"
                        print(f"flip {n}: {rl} -> Cross {'NEXT' if result_win else 'RETRY'} ({now-t0:.1f}s)", flush=True)
                        ctl(["+0:4000", "+300:0"])
                        victory_pressed = True
                        last_tap = now
                    continue
                if victory_seen and victory_pressed:
                    print(f"flip {n}: {'victory' if result_win else 'try again'} dismissed -> {'next level' if result_win else 'tutorial retry'} ({now-t0:.1f}s)", flush=True)
                    if not result_win:
                        misses = {}
                        retries += 1
                        if retries > MAX_RETRIES:
                            stop_reason = f"TRY AGAIN retry cap ({MAX_RETRIES}) reached"
                            print(f"controller stop: {stop_reason}", flush=True)
                            break
                    else:
                        retries = 0
                    peg_track = {}
                    rail_cache = None
                    victory_seen = 0.0
                    victory_pressed = False
                    phase = "tutorial"
                    guide_mode = False
                    sent_tutorial_hold = False
                    action_flip = n
                    hold_until = now + 0.15
                    big_gap_until = 0.0
                    shots = 0
                    pre_counts = None
                    last_target = None
                    aim_attempts = 0
                    settled_ex = None
                    fired_target = None
                    continue
            if phase == "aim":
                if n <= action_flip + 2 or now < hold_until:
                    continue
                if prompt and not bottom_buttons(im):
                    # Give the bubble time to clear: tapping again before the
                    # bubble is gone fires the loaded ball by accident.
                    print(f"flip {n}: prompt bubble during aim -> Cross", flush=True)
                    ctl(["+0:0:128:128", "+30:4000", "+300:0"])
                    action_flip = n; hold_until = now + 0.8
                    continue
                if gp:
                    # Tutorial "AIM WITH THE LEFT STICK" panel: the game waits
                    # for a left-stick move before the OK/Cross button accepts.
                    # That Cross also reaches the aiming state and fires the
                    # ball, so go to flight instead of aiming on the fading guide.
                    if now - last_tap > 1.2:
                        print(f"flip {n}: AIM overlay during aim -> left+Cross", flush=True)
                        ctl(["+0:0:0:128", "+80:4000:0:128", "+330:0"])
                        last_tap = now
                        action_flip = n; hold_until = now + 1.0
                        # Go back to the tutorial gate: it waits for the
                        # panel to clear, then enters aim again.
                        phase = "tutorial"
                        sent_tutorial_hold = True
                    continue
                # A single frame with no orange peg is usually a hit animation
                # covering the last peg, not a clear; wait for the game's result
                # screen (plaque + bottom buttons) instead.
                gd = guide_line(im)
                if gd is not None:
                    guide_mode = True
                if guide_mode:
                    if gd is None:
                        # The guide dots are additive and nearly invisible over
                        # the bright sky, so a near-horizontal aim at a top
                        # corner peg loses its guide line.  If the last error
                        # was close, fire instead of wandering off the target.
                        if no_guide_since is None:
                            no_guide_since = now
                        if now - no_guide_since > 1.5 and now - last_action_time > 0.5:
                            # The goal panel's left+Cross press leaves the aim
                            # at the left limit, where the guide runs along the
                            # top bar as tiny dots the filter cannot use
                            # (out/frames/px_final/flip-7062.png).  Two right
                            # pushes move it back onto the board; only then
                            # alternate.
                            if absent_nudges < 2:
                                val = 255
                            else:
                                val = 0 if hold_dir > 0 else 255
                            print(f"flip {n}: guide absent -> nudge {'left' if val == 0 else 'right'} #{absent_nudges+1}", flush=True)
                            ctl([f"+0:0:{val}:128", "+350:0:128:128"])
                            hold_dir = -hold_dir
                            absent_nudges += 1
                            last_action_time = now; last_hold_dur = 350
                            hold_until = now + 0.5
                            action_flip = n
                            no_guide_since = now
                        continue
                    no_guide_since = None
                    absent_nudges = 0
                    rail = rail_cache if rail_cache is not None else rail_mask(im)
                    aim_side = 1 if gd[1][0] >= 0 else -1
                    target, tgt_peg, why = choose_target(orange, blue, PIVOT_X, PIVOT_Y, 103.0, misses, last_target, rail, aim_side)
                    if tgt_peg is None:
                        # Zero orange pegs with a ball ready: the tutorial
                        # puts up a modal banner ("BALLS LEFT!") and waits
                        # for Cross before the VICTORY screen.  Press Cross.
                        if no_orange_since is None:
                            no_orange_since = now
                        elif now - no_orange_since > 2.0 and len(blue) > 0 and now - last_action_time > 0.6:
                            print(f"flip {n}: no orange pegs -> Cross (advance banner) pegs={len(orange)}/{len(blue)}", flush=True)
                            ctl(["+0:0:128:128", "+30:4000", "+300:0"])
                            action_flip = n; hold_until = now + 0.8
                            last_action_time = now; last_hold_dur = 0
                            no_orange_since = now
                        elif n % 60 == 0:
                            print(f"flip {n}: aim wait no orange target pegs={len(orange)}/{len(blue)}", flush=True)
                        continue
                    no_orange_since = None
                    mean, d, cnt, model = gd
                    if cnt < 4:
                        continue
                    aim_pt, bank = aim_point(tgt_peg, misses, orange, blue, im)
                    ex_raw = trajectory_error(gd, aim_pt)
                    gdeg = math.degrees(math.atan2(d[0], d[1]))
                    if last_target != tgt_peg:
                        last_target = tgt_peg
                        aim_attempts = 0
                        settled_ex = None
                        prev_ex = None
                        err_hist = []
                    err_hist.append(ex_raw)
                    if len(err_hist) > 3:
                        err_hist.pop(0)
                    ex = float(np.median(err_hist))
                    last_err = ex
                    print(f"flip {n}: guide={gdeg:.1f} dots={cnt} target={tgt_peg} why={why}/{bank} err={ex:.1f}px (raw {ex_raw:.1f}) pegs={len(orange)}/{len(blue)} shots={shots}", flush=True)
                    # The guide takes about two captured frames to show a
                    # stick hold.  Acting every frame stacks corrections and
                    # oscillates, so wait for the spacing and a stable error.
                    min_gap = 0.85 if last_hold_dur >= 200 else 0.42
                    if now - last_action_time < min_gap or now < big_gap_until:
                        continue
                    if prev_ex is not None and abs(ex - prev_ex) > 12.0:
                        prev_ex = ex
                        continue
                    prev_ex = ex
                    fire_now = False
                    if abs(ex) <= 3.0 and cnt >= 3:
                        # A steady sub-3 px median on any guide (the median
                        # already spans 3 frames) is on target.
                        fire_now = True
                    elif abs(ex) <= 8.0 and abs(ex_raw) <= 10.0 and cnt >= 8:
                        # A long guide gives a trusted reading.  Fire on it
                        # at once: waiting one more frame to confirm the error
                        # let the aim drift on and turned a 4-6 hold shot into
                        # 20-30 holds (level 1 shot 9 took 29; px_test log).
                        fire_now = True
                    elif abs(ex) <= 10.0:
                        # Near-vertical guides show only 4-5 dots; the old
                        # cnt>=5 gate kept a -1.8 px settled aim from firing
                        # for 60 flips until it drifted (px_test flip 2622).
                        if settled_ex is not None and abs(ex - settled_ex) <= 6.0:
                            fire_now = True
                        else:
                            settled_ex = ex
                            aim_attempts += 1
                            if aim_attempts >= MAX_AIM_HOLDS:
                                print(f"flip {n}: aim cap {MAX_AIM_HOLDS} reached -> fire anyway", flush=True)
                                fire_now = True
                            else:
                                print(f"flip {n}: aim settle err={ex:.1f}px", flush=True)
                                continue
                    elif aim_attempts >= 10 and abs(ex) <= 16.0:
                        fire_now = True
                    elif aim_attempts >= MAX_AIM_HOLDS:
                        if abs(ex) > 30.0:
                            print(f"flip {n}: aim cap {MAX_AIM_HOLDS} at {ex:.1f}px -> retarget", flush=True)
                            misses[tgt_peg] = misses.get(tgt_peg, 0) + 1
                            last_target = None
                            aim_attempts = 0
                            settled_ex = None
                            prev_ex = None
                            err_hist = []
                            continue
                        print(f"flip {n}: aim cap {MAX_AIM_HOLDS} reached -> fire anyway", flush=True)
                        fire_now = True
                    if fire_now:
                        if shots >= MAX_SHOTS:
                            stop_reason = f"shot cap ({MAX_SHOTS}) reached on this level"
                            print(f"controller stop: {stop_reason}", flush=True)
                            break
                        print(f"flip {n}: FIRE shot {shots+1} (err={ex:.1f}px, attempts={aim_attempts}) pre pegs={len(orange)}/{len(blue)} guide={gdeg:.1f} frame=flip-{n}", flush=True)
                        ctl(["+0:0:128:128", "+30:4000", "+300:0"])
                        action_flip = n; fire_flip = n; fire_time = now; last_fire_time = now
                        last_action_time = now; last_hold_dur = 0; prev_ex = None
                        hold_until = now + 0.25
                        no_guide_since = None
                        pre_counts = (len(orange), len(blue))
                        shots += 1
                        aim_attempts = 0
                        last_target = None
                        settled_ex = None
                        err_hist = []
                        fired_target = tgt_peg
                        shot_absent = False
                        refires = 0
                        phase = "flight"
                        continue
                    direction = "right" if ex > 0 else "left"
                    val = 255 if ex > 0 else 0
                    if abs(ex) > 200.0:
                        # Cross-over / far target: the aim keeps rotating
                        # after release, so let it settle a little longer
                        # than a fine-tune hold before acting again.
                        dur = int(max(90, min(350, abs(ex) * 2.2)))
                        big_gap_until = now + 0.60
                    else:
                        dur = int(max(90, min(350, abs(ex) * 2.2)))
                        big_gap_until = 0.0
                    print(f"flip {n}: hold {direction} val={val} dur={dur}ms (err={ex:.1f}px)", flush=True)
                    ctl([f"+0:0:{val}:128", f"+{dur}:0:128:128"])
                    action_flip = n; hold_until = now + max(dur / 1000.0 + 0.15, 0.38)
                    last_action_time = now; last_hold_dur = dur; hold_dir = 1 if ex > 0 else -1
                    prev_ex = None
                    err_hist = []
                    aim_attempts += 1
                    continue
                if aim is None:
                    continue
                if rate is None:
                    if rate_test_start is None:
                        rate_test_start = aim
                        rate_test_at = now
                        print(f"flip {n}: calibrate aim rate from {aim:.1f} deg -> right hold 400ms", flush=True)
                        ctl(["+0:0:255:128", "+400:0:128:128"])
                        action_flip = n; hold_until = now + 0.35
                        continue
                    if now >= rate_test_at + 0.8:
                        delta = aim - rate_test_start
                        if abs(delta) > 2.0:
                            rate = abs(delta) / 0.4
                            print(f"flip {n}: aim rate {rate:.1f} deg/s (delta {delta:.1f})", flush=True)
                        else:
                            # The aim breakpoint is exhausted after the first
                            # level, so `aim` is stale and never moves.  After
                            # two no-move tests, aim by the guide line instead.
                            rate_fails += 1
                            if rate_fails >= 2:
                                print(f"flip {n}: aim stale (no move) -> guide mode", flush=True)
                                guide_mode = True
                                continue
                            print(f"flip {n}: aim rate test no move (delta {delta:.1f}) -> left hold", flush=True)
                            ctl(["+0:0:0:128", "+400:0:128:128"])
                            rate_test_start = aim
                            rate_test_at = now
                            hold_until = now + 0.35
                            action_flip = n
                        continue
                    continue
                target, tgt_peg, why = choose_target(orange, blue, PIVOT_X, PIVOT_Y, 103.0)
                err = target - aim
                if last_target != tgt_peg:
                    last_target = tgt_peg
                    aim_attempts = 0
                print(f"flip {n}: aim={aim:.1f} target={target:.1f} peg={tgt_peg} why={why} err={err:.1f} pegs={len(orange)}/{len(blue)} shots={shots}", flush=True)
                if abs(err) <= TOL or (aim_attempts >= 8 and abs(err) <= 8.0) or aim_attempts >= MAX_AIM_HOLDS:
                    if shots >= MAX_SHOTS:
                        stop_reason = f"shot cap ({MAX_SHOTS}) reached on this level"
                        print(f"controller stop: {stop_reason}", flush=True)
                        break
                    print(f"flip {n}: FIRE shot {shots+1} (err={err:.1f}, attempts={aim_attempts}) pre pegs={len(orange)}/{len(blue)} aim={aim:.1f} frame=flip-{n}", flush=True)
                    ctl(["+0:0:128:128", "+30:4000", "+180:0"])
                    action_flip = n; fire_flip = n; fire_time = now
                    hold_until = now + 0.15
                    pre_counts = (len(orange), len(blue))
                    shots += 1
                    aim_attempts = 0
                    last_target = None
                    flight_probe_aim = None
                    flight_probe_done = False
                    flight_probe_time = now + 4.0
                    refires = 0
                    phase = "flight"
                    continue
                direction = "right" if err > 0 else "left"
                val = 255 if err > 0 else 0
                dur = int(max(30, min(650, abs(err) / rate * 1000.0)))
                print(f"flip {n}: hold {direction} val={val} dur={dur}ms (err={err:.1f})", flush=True)
                ctl([f"+0:0:{val}:128", f"+{dur}:0:128:128"])
                action_flip = n; hold_until = now + max(dur / 1000.0 + 0.15, 0.38)
                aim_attempts += 1
                continue
            if phase == "dismiss":
                if n <= action_flip + 2 or now < hold_until:
                    continue
                if prompt:
                    ctl(["+0:0:128:128", "+30:4000", "+300:0"])
                    action_flip = n; hold_until = now + 0.35
                    continue
                print(f"flip {n}: prompt dismissed -> flight", flush=True)
                phase = "flight"
                action_flip = n
                hold_until = now + 0.15
                flight_probe_time = max(flight_probe_time, now + 3.0)
                continue
            if phase == "flight":
                if n <= action_flip + 2 or now < hold_until:
                    continue
                if prompt and not bottom_buttons(im):
                    print(f"flip {n}: shots-left prompt -> Cross (pegs={len(orange)}/{len(blue)})", flush=True)
                    ctl(["+0:0:128:128", "+30:4000", "+300:0"])
                    action_flip = n; hold_until = now + 0.35
                    phase = "dismiss"
                    continue
                gd = guide_line(im)
                if gd is None:
                    shot_absent = True
                    if no_guide_since is None:
                        no_guide_since = now
                    if (now - no_guide_since > 2.0
                            and now - last_action_time > 1.5):
                        # The ball has resolved but the guide is not visible:
                        # the aim sits at the left limit where the guide runs
                        # along the top bar as tiny dots (flip-9960.png).
                        # Push right to bring it back onto the board.
                        # The aim can sit at either limit (left: flip-9960.png,
                        # right: flip-4176.png), so alternate the push.
                        val = 255 if hold_dir > 0 else 0
                        print(f"flip {n}: flight guide absent -> nudge {'right' if val else 'left'} pegs={len(orange)}/{len(blue)}", flush=True)
                        ctl([f"+0:0:{val}:128", "+400:0:128:128"])
                        hold_dir = -hold_dir
                        last_action_time = now
                        no_guide_since = now
                        action_flip = n; hold_until = now + 0.4
                    elif n % 60 == 0:
                        print(f"flip {n}: flight wait pegs={len(orange)}/{len(blue)}", flush=True)
                    continue
                no_guide_since = None
                if not shot_absent:
                    # The guide line is still drawn: the Cross press has not reached the
                    # game yet. Do not mistake this for the next ball; re-send the press.
                    if now - last_fire_time > 1.2:
                        refires += 1
                        if refires > MAX_REFIRES:
                            stop_reason = f"shot did not launch after {MAX_REFIRES} Cross re-sends"
                            print(f"controller stop: {stop_reason}", flush=True)
                            break
                        print(f"flip {n}: shot not launched -> re-fire Cross ({refires}/{MAX_REFIRES})", flush=True)
                        ctl(["+0:0:128:128", "+30:4000", "+300:0"])
                        last_fire_time = now
                        hold_until = now + 0.15
                        action_flip = n
                    continue
                mean, d, cnt, model = gd
                if len(orange) == 0:
                    # All orange pegs are gone: the last-orange celebration
                    # and result fade draw stray dot blobs, so only a real
                    # guide (4+ dots) counts as the next ball.  The aim phase
                    # then fires the remaining free balls at the bucket; the
                    # result_screen check above handles VICTORY first.
                    if cnt < 5:
                        continue
                    if len(blue) == 0:
                        continue
                gdeg = math.degrees(math.atan2(d[0], d[1]))
                if fired_target is not None:
                    if fired_target in orange:
                        misses[fired_target] = misses.get(fired_target, 0) + 1
                        print(f"flip {n}: target {fired_target} missed (count {misses[fired_target]})", flush=True)
                    else:
                        misses.pop(fired_target, None)
                    fired_target = None
                settled_ex = None
                print(f"flip {n}: next ball ready (guide={gdeg:.1f} dots={cnt}) post pegs={len(orange)}/{len(blue)} frame=flip-{n} after shot {shots} pre={pre_counts}", flush=True)
                phase = "aim"
                guide_mode = True
                action_flip = n
                hold_until = now + 0.05
                rate_test_start = None
                continue
            if phase == "win":
                if n % 10 == 0:
                    print(f"flip {n}: win/transition gp={gp} prompt={prompt} aim={aim} pegs={len(orange)}/{len(blue)} ({now-win_started:.1f}s)", flush=True)
                if len(orange) > 0 and now - win_started > 1.0 and guide_line(im) is not None:
                    print(f"flip {n}: win false positive, orange pegs remain -> aim", flush=True)
                    phase = "aim"
                    guide_mode = True
                    absent_nudges = 0
                    settled_ex = None
                    action_flip = n
                    hold_until = now + 0.05
                    continue
                if prompt and not bottom_buttons(im):
                    ctl(["+0:0:128:128", "+30:4000", "+300:0"])
                    action_flip = n; hold_until = now + 0.35
                continue
    finally:
        if p.poll() is None:
            p.kill()
        try:
            p.wait(timeout=5)
        except Exception:
            pass
        log.close()
    if stop_reason:
        print(f"stopped: {stop_reason}", flush=True)
    print("done", flush=True)

if __name__ == "__main__":
    main()

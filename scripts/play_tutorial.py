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
FLIP_EVERY = max(1, int(os.environ.get("PLAY_FLIP_EVERY", "4")))
# Hard caps so a stuck board or a noisy frame can never loop forever.
MAX_AIM_HOLDS = 16   # stick holds on one target before firing anyway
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
GUIDE_K = 0.0017
TOL = 2.0  # degrees; the aim moves in 3-degree steps
RATE_FALLBACK = 39.4  # deg/s of guest time, measured by the calibration hold
# (qg) Fine aim with the game's small-step buttons (D-pad left/right, L1/R1):
# measured 0.8-1.05 deg per 600 ms hold and 0.15-0.3 deg per 70 ms tap in the
# probe runs qg_probe2 and qg_probe3, a steady 1.6 deg/s that does not depend
# on the pad-poll phase the way the stick holds do.
FINE_DEG_S = 1.6
FINE_MAX_DEG = 6.0

# (qg) Aim-lattice probe (PLAY_PROBE=1): on the first tutorial board the
# controller sends one input per step, waits for the guide to settle and
# prints the guide angle (family alpha and chord) after it.  Measures the
# degrees per D-pad / L1 / R1 tap, per short stick hold, per partial stick
# deflection and with L2/R2 held.  It fires nothing and stops after the plan.
PROBE = os.environ.get("PLAY_PROBE", "") not in ("", "0")
_PROBE_PLAN = [
    ("base", [], 0.4),
    ("dpad-right x1", ["+0:20:128:128", "+70:0:128:128"], 1.4),
    ("dpad-right x2", ["+0:20:128:128", "+70:0:128:128", "+400:20:128:128", "+470:0:128:128"], 1.6),
    ("dpad-left x1", ["+0:80:128:128", "+70:0:128:128"], 1.4),
    ("R1 x1", ["+0:800:128:128", "+70:0:128:128"], 1.4),
    ("R1 x1 b", ["+0:800:128:128", "+70:0:128:128"], 1.4),
    ("L1 x1", ["+0:400:128:128", "+70:0:128:128"], 1.4),
    ("dpad-right 30ms", ["+0:20:128:128", "+30:0:128:128"], 1.4),
    ("stick right 70ms", ["+0:0:255:128", "+70:0:128:128"], 1.6),
    ("stick left 70ms", ["+0:0:0:128", "+70:0:128:128"], 1.6),
    ("stick right 110ms", ["+0:0:255:128", "+110:0:128:128"], 1.6),
    ("stick left 110ms", ["+0:0:0:128", "+110:0:128:128"], 1.6),
    ("stick right lx200 150ms", ["+0:0:200:128", "+150:0:128:128"], 1.6),
    ("stick left lx56 150ms", ["+0:0:56:128", "+150:0:128:128"], 1.6),
    ("stick right lx160 150ms", ["+0:0:160:128", "+150:0:128:128"], 1.6),
    ("stick left lx96 150ms", ["+0:0:96:128", "+150:0:128:128"], 1.6),
    ("L2 + stick right 150ms", ["+0:100:255:128", "+150:0:128:128"], 1.6),
    ("stick left 150ms", ["+0:0:0:128", "+150:0:128:128"], 1.6),
    ("R2 + stick right 150ms", ["+0:200:255:128", "+150:0:128:128"], 1.6),
]
_PROBE_PLAN2 = [
    ("base", [], 0.4),
    ("dpad-right 300ms", ["+0:20:128:128", "+300:0:128:128"], 1.6),
    ("dpad-right 600ms", ["+0:20:128:128", "+600:0:128:128"], 1.8),
    ("dpad-right 1200ms", ["+0:20:128:128", "+1200:0:128:128"], 2.4),
    ("dpad-left 600ms", ["+0:80:128:128", "+600:0:128:128"], 1.8),
    ("L1 600ms", ["+0:400:128:128", "+600:0:128:128"], 1.8),
    ("R1 600ms", ["+0:800:128:128", "+600:0:128:128"], 1.8),
    ("dpad-left 1200ms", ["+0:80:128:128", "+1200:0:128:128"], 2.4),
    ("stick right 190ms", ["+0:0:255:128", "+190:0:128:128"], 1.8),
    ("stick left 190ms", ["+0:0:0:128", "+190:0:128:128"], 1.8),
    ("stick right 300ms", ["+0:0:255:128", "+300:0:128:128"], 1.8),
    ("stick left 300ms", ["+0:0:0:128", "+300:0:128:128"], 1.8),
]
if PROBE and os.environ.get("PLAY_PROBE") == "2":
    _PROBE_PLAN = _PROBE_PLAN2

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
    """8-connected components as (n, cx, cy, minx, miny, maxx, maxy), same result
    as the per-pixel BFS, in the same order (first pixel in row-major order).
    The BFS took 98-182 ms per mask on a 1280x720 board (qa_final flip-13578:
    orange 98 ms, blue 150 ms, guide 182 ms), and five masks per aim frame made
    the controller fall a full captured frame behind the guest: a 250 ms hold
    issued on frame F showed up in frame F+3, so the aim loop probed blindly.
    Run-length union-find is 3-6x faster (28 ms per mask) and matches the BFS
    exactly on the qa_final frames (same components, centroids and boxes)."""
    h, w = mask.shape
    d = np.diff(mask.astype(np.int8), axis=1, prepend=0, append=0)
    sy, sx = np.nonzero(d == 1)
    ex = np.nonzero(d == -1)[1]
    nr = int(len(sy))
    if nr == 0:
        return []
    parent = list(range(nr))

    def find(a):
        while parent[a] != a:
            parent[a] = parent[parent[a]]
            a = parent[a]
        return a

    row_start = np.searchsorted(sy, np.arange(h + 1))
    for r in range(h - 1):
        a0, a1 = int(row_start[r]), int(row_start[r + 1])
        b0, b1 = int(row_start[r + 1]), int(row_start[r + 2])
        if a0 == a1 or b0 == b1:
            continue
        i, j = a0, b0
        while i < a1 and j < b1:
            ax1 = int(ex[i]) - 1
            bx1 = int(ex[j]) - 1
            if int(sx[i]) <= bx1 + 1 and int(sx[j]) <= ax1 + 1:
                ra, rb = find(i), find(j)
                if ra != rb:
                    if ra < rb:
                        parent[rb] = ra
                    else:
                        parent[ra] = rb
            if ax1 < bx1:
                i += 1
            else:
                j += 1
    agg = {}
    order = []
    for i in range(nr):
        r = find(i)
        x0 = int(sx[i]); x1 = int(ex[i]) - 1; y = int(sy[i]); ln = x1 - x0 + 1
        g = agg.get(r)
        if g is None:
            agg[r] = [ln, (x0 + x1) * ln / 2.0, y * ln, x0, y, x1, y]
            order.append(r)
        else:
            g[0] += ln; g[1] += (x0 + x1) * ln / 2.0; g[2] += y * ln
            if x0 < g[3]: g[3] = x0
            if x1 > g[5]: g[5] = x1
            g[6] = y
    out = []
    for r in order:
        g = agg[r]
        if g[0] >= minarea:
            out.append((g[0], g[1] / g[0], g[2] / g[0], g[3], g[4], g[5], g[6]))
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
    """Trimmed least-squares v = a*u^2 + b*u + c through the guide dots.
    The old RANSAC over triples picked different 3-dot parabolas from frame
    to frame: at a fixed aim the predicted error swung +-40 px
    (pz_final_controller.log flip 1974..2004 on one target).  Plain least
    squares on the clean combined dot set fits to under 1 px residual
    (px_final flip-7224.png..7260.png), with one trim pass for a stray speck."""
    u = np.asarray(u, float); v = np.asarray(v, float)
    if len(u) < 3:
        return None
    c = None
    for _ in range(3):
        A = np.vstack([u * u, u, np.ones(len(u))]).T
        try:
            c, _, _, _ = np.linalg.lstsq(A, v, rcond=None)
        except np.linalg.LinAlgError:
            return None
        r = np.abs(A @ c - v)
        thr = max(2.5, 2.5 * float(np.median(r)) + 1.0)
        keep = r <= thr
        if int(keep.sum()) == len(u) or int(keep.sum()) < 3:
            break
        u = u[keep]; v = v[keep]
    return tuple(float(x) for x in c)

def _fit_kquad(u, v, K=None):
    """One-parameter ballistic fit for short guides: v = m*u + A*u^2 with
    m = cot(alpha) and A = K/(2 sin^2 alpha), direction sign fixed by the
    side of the dots.  GUIDE_K = 0.0017 was measured from the free fits of
    the guide dots (0.0015..0.0021, px_final flip-7224..7656, pz_final
    flip-3258..3420).  Returns (m, A) or None."""
    K = GUIDE_K if K is None else K
    u = np.asarray(u, float); v = np.asarray(v, float)
    if len(u) < 3:
        return None
    side = 1.0 if u.mean() >= 0 else -1.0
    best = None
    for a in np.arange(5.0, 176.0, 0.5):
        s = math.sin(math.radians(a))
        m = math.cos(math.radians(a)) / (side * s)
        A = K / (2.0 * s * s)
        sc = float(np.median(np.abs(m * u + A * u * u - v)))
        if best is None or sc < best[0]:
            best = (sc, m, A)
    return None if best is None else (best[1], best[2])

def _k_to_x(kf):
    """Expand y = PIVOT_Y + m*u + A*u^2 (u = x - PIVOT_X) into x-coefficients."""
    if kf is None:
        return None
    m, A = kf
    a2 = A
    a1 = m - 2.0 * A * PIVOT_X
    a0 = PIVOT_Y - m * PIVOT_X + A * PIVOT_X * PIVOT_X
    return (a2, a1, a0)

BEAM_R = 100.0   # muzzle distance from the pivot (muzzle-origin model)

def beam_guide(im):
    """The tutorial's continuous SUPER GUIDE (level 3+): a 3-5 px bright core
    with coloured edges from the launcher muzzle to the first collision or the
    screen edge.  qb_final flip-9480: white core from (1221,191) to the peg at
    (1335,355); flip-13884: rainbow beam from (1238,173) to the bottom-right
    corner; flip-8400: pink beam to (1478,801); flip-10350: yellow beam from
    (1229,185) to the peg at (1335,355).  guide_line only accepts 15-30 px
    dots, so the flight loop nudged to the timeout (flip 8094..15972).

    The core is near-white: the white beam reads (255,255,255), the yellow
    beam (255,255,246) and (255,255,240) (qb_final flip-10350), so the mask is
    R,G >= 240 and B >= 230.  The ball trail also has a white core (flip-10350
    at (1395,200), flip-9450 at (1168,200)).  Each row holds the thin runs
    (1..14 px wide: the core is 3-5 px, pipe highlights and banners are
    wider); a chain starts at any thin run in the top rows (y <= 250: the
    muzzle sits on the launcher and its x changes with the aim, qd_final
    frames 10302..16000 read x 990..1502 at y 220) and follows the run
    nearest the slope-predicted x (|dx - predicted| <= 5, the ball trail's
    white core crossing the beam is rejected, qb_final flip-9450).  The
    longest chain wins: the level 1-03 pipes board draws a short first arc
    to the first peg plus a coloured bounce arc (qd_final flip 9984: first
    arc (1069,235)..(1035,400)), and its muzzle highlight is a 13-row stub
    at (1137,130..142).  Returns the guide_line tuple plus a beam flag:
    (mean, tangent, count, model, far, points, True), or None."""
    R = im[:, :, 0].astype(np.int16)
    G = im[:, :, 1].astype(np.int16)
    B = im[:, :, 2].astype(np.int16)
    w = (R >= 240) & (G >= 240) & (B >= 230)
    w[:110, :] = False; w[920:, :] = False; w[:, :540] = False; w[:, 1700:] = False
    rows = []
    for y in range(110, 920):
        xs = np.where(w[y])[0]
        if len(xs) == 0:
            rows.append((y, []))
            continue
        runs = []
        s = xs[0]; p = xs[0]
        for x in xs[1:]:
            if x - p > 2:
                runs.append((s, p)); s = x
            p = x
        runs.append((s, p))
        rows.append((y, [(a + b) / 2.0 for a, b in runs if 1 <= b - a <= 14]))

    def follow(sy, sx):
        pts = [(sx, float(sy))]
        prev = sx
        slope = None
        gap = 0
        for y, cands in rows[sy - 110 + 1:]:
            if not cands:
                gap += 1
                if gap > 70:
                    break
                continue
            if slope is None:
                c = min(cands, key=lambda x: abs(x - prev))
                if abs(c - prev) > 15:
                    gap += 1
                    if gap > 70:
                        break
                    continue
                slope = c - prev
            else:
                # Follow the beam's own slope: the ball trail's white core can
                # cross the beam near a peg (qb_final flip-9450: trail at
                # (1320,295), beam at (1346,295), 9 px apart at y=340), and a
                # nearest-run step jumped onto it.  A 5 px gate around the
                # predicted x rejects the crossing trail.
                xp = prev + slope
                c = min(cands, key=lambda x: abs(x - xp))
                if abs(c - xp) > 5:
                    gap += 1
                    if gap > 70:
                        break
                    continue
                slope = 0.7 * slope + 0.3 * (c - prev)
            pts.append((c, float(y))); prev = c; gap = 0
        return pts

    def fit_of(pts):
        P = np.array(pts, float)
        if len(P) > 120:
            # Evenly spaced subsample: the family fit does not need every row
            # and 3560 angles x 120 points keeps the call at ~10 ms.
            idx = np.linspace(0, len(P) - 1, 120).astype(int)
            P = P[idx]
        mean = P.mean(axis=0)
        C = np.cov(P.T)
        wv, vv = np.linalg.eigh(C)
        d = vv[:, int(np.argmax(wv))]
        if (mean[0] - PIVOT_X) * d[0] + (mean[1] - PIVOT_Y) * d[1] < 0:
            d = -d
        return beam_alpha((mean, d, len(P), None, None, P, True))

    # Several thin white lines can start in the top rows (the beam, its
    # bounce arc, the ball trail); fit the longest chains first and keep the
    # longest prefix that fits the muzzle-origin beam family (rms <= 2.5 px).
    # One start per line: a candidate is kept only when no thin run sits
    # within 4 px of it in the 6 rows above (the same line followed from
    # lower rows would only repeat the chain).
    starts = []
    for y, cands in rows[:250 - 110 + 1]:
        for sx in cands:
            dup = False
            for yy, cc in rows[max(0, y - 6 - 110):y - 110]:
                if any(abs(sx - c) <= 4 for c in cc):
                    dup = True
                    break
            if not dup:
                starts.append((y, sx))
    chains = []
    for y, sx in starts:
        pts = follow(y, sx)
        if len(pts) >= 12:
            chains.append(pts)
    chains.sort(key=len, reverse=True)
    best = None
    for pts in chains[:8]:
        for frac in (1.0, 0.8, 0.6, 0.45, 0.3):
            m = int(len(pts) * frac)
            if m < 60:
                break
            a = fit_of(pts[:m])
            if a is not None and a[1] <= 2.5:
                key = (a[1] - 0.0005 * m, -m)
                if best is None or key < best[0]:
                    best = (key, pts[:m])
                break
    if best is None:
        return None
    pts = best[1]
    # A real beam reads 126-750 points (qb_final 137-747, qd_final 217-716,
    # qd_final2 flip-11778 126); an 18-point white stub at (845,235)..(828,286)
    # on the level-1-01 field board fit the family at -58.9 deg and drove
    # 400 ms holds on three frames (qd_final2 flip 3192/8430/10602).
    if len(pts) < 60:
        return None
    P = np.array(pts, float)
    span = P.max(axis=0) - P.min(axis=0)
    if span[1] < 70:
        return None
    mean = P.mean(axis=0)
    C = np.cov(P.T)
    wv, vv = np.linalg.eigh(C)
    d = vv[:, int(np.argmax(wv))]
    if (mean[0] - PIVOT_X) * d[0] + (mean[1] - PIVOT_Y) * d[1] < 0:
        d = -d
    if abs(d[0]) > abs(d[1]) * 0.9:
        coef = _fit_quad(P[:, 0], P[:, 1])
        model = ("y_of_x", coef) if coef is not None else None
    else:
        coef = _fit_quad(P[:, 1], P[:, 0])
        model = ("x_of_y", coef) if coef is not None else None
    proj = (P[:, 0] - PIVOT_X) * d[0] + (P[:, 1] - PIVOT_Y) * d[1]
    far = tuple(float(q) for q in P[int(np.argmax(proj))])
    return mean, d, len(P), model, far, P, True

def guide_end_collision(far, pegs):
    """True when a dot guide that stops short of the target stops at a real
    collision: a peg within 40 px of the guide's far dot (the last dot sits
    on the peg's edge) or the top bar (y <= 150).  A chain that just ends in
    mid-air is a truncated reading (guide dots over the bright sky are not
    detected), not an obstruction.  qe2_final level 3 logged 45 "guide ends
    NNpx before ... -> blocked, retarget" and 17 "all blocked, aim anyway"
    whose far dots were 30..287 px from the nearest peg; the retarget reset
    aim_attempts to 0 each time and burned 300 flips plus 6 aim caps."""
    if far[1] <= 150.0:
        return True
    for q in pegs:
        if math.hypot(far[0] - q[0], far[1] - q[1]) <= 40.0:
            return True
    return False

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
    # Dots over the lower sky right below the launcher are additive pale cyan on
    # a slightly darker sky: qb_t3 flip-2112.png reads (106,215,239) /
    # (84,209,234) -- G 209-218 is below the m_cyan G>232 gate and above the
    # m_blue G<180 gate, so a near-vertical guide was invisible ("guide
    # absent" -> 350 ms nudge, +33 deg).  The blue peg/rail glow (158,220,247)
    # stays out: R 158 > 145 and G-R 62 < 85.
    m_cyan2 = (B > 225) & (G > 195) & (R < 145) & ((G - R) > 85) & ((B - G) < 45)
    m = m_blue | m_cyan | m_cyan2
    # Keep the x cut at 540/1700: the side HUD panels hold bright blue
    # crystals that looked like 4-dot guide lines when the cut was wider.
    # Near-horizontal aims at the top corners run through y 85-150, so cut
    # at y 80, exclude the guide wheel box, and cut the top-right crystal box.
    m[:110, :] = False; m[920:, :] = False; m[:, :540] = False; m[:, 1700:] = False
    pts = []
    for n, x, y, x0, y0, x1, y1 in components(m, 8):
        w = x1 - x0 + 1; h = y1 - y0 + 1
        # Near-vertical dots are clipped by the launcher wheel gap and read
        # 17x22 / n=253..312 (qb_t3 flip-2112.png); the old 200..500 / 18..28
        # box dropped the h=17 ones and the n=86..141 lead dots.  The pipes
        # board's 10-15 px SUPER GUIDE squares (qe2_final 7700: (1210,267)
        # 12x10 n=63, (1226,308) 15x12 n=104) stay OUT: the (qf) small-dot
        # box (40<=n<140, 6<=w<=20, r>=140 px) was A/B-tested -- qf2_final
        # (with it) 14 aim caps and 2 orange pegs left on level 3 against
        # qe2_final (without it) 9 aim caps and 1 orange peg left -- so the
        # (qg) tree keeps the 15..30 px / n>=140 box only.
        if 140 <= n <= 560 and 15 <= w <= 30 and 15 <= h <= 30:
            pts.append((x, y))
    nb = len(pts)
    # The magenta first dots of the guide are smaller (13-16 px) but lie on
    # the same parabola; adding them steadies the quadratic fit on short
    # guides (px_final flip-7404.png: 6 blue dots alone swung the predicted
    # error by +-100 px, pz_final flip-3396..3420.png).
    pg = pink_dots(im)
    if pg:
        pts = [(float(q[0]), float(q[1])) for q in pg] + [(x, y) for (x, y) in pts if all(abs(x - q[0]) > 6 or abs(y - q[1]) > 6 for q in pg)]
    # Chain from the launcher: keep the dots that follow the nearest dot in
    # steps of <= 36 px.  The relaxed dot box (see above) also catches blue
    # background bits ((1507,23),(667,350),(1113,694) in qb_t3 flip-2112.png);
    # the guide chain is the run that starts at the dot nearest the pivot.
    if len(pts) < 3:
        return beam_guide(im)
    P = np.array(pts, float)
    r2 = (P[:, 0] - PIVOT_X) ** 2 + (P[:, 1] - PIVOT_Y) ** 2
    # Group dots that sit within 40 px of each other (one guide chain), keep
    # the largest group (tie: nearest the pivot).
    lab = list(range(len(P)))
    for i in range(len(P)):
        for j in range(i + 1, len(P)):
            if math.hypot(P[i, 0] - P[j, 0], P[i, 1] - P[j, 1]) <= 40.0:
                li, lj = lab[i], lab[j]
                if li != lj:
                    lab = [li if q == lj else q for q in lab]
    groups = {}
    for i, q in enumerate(lab):
        groups.setdefault(q, []).append(i)
    best = max(groups.values(), key=lambda g: (len(g), -min(r2[i] for i in g)))
    pts = [tuple(P[i]) for i in best]
    if len(pts) < 5:
        # The continuous beam (SUPER GUIDE ribbon) is the better reading when
        # a 3-4 dot chain is all the dot pass found (qe2_final 8604: a white
        # beam of 100 points, but 3 bits formed a 3-dot chain and took the
        # dot path, where the family fit is None).
        bg = beam_guide(im)
        if bg is not None:
            return bg
    if len(pts) < 3:
        return beam_guide(im)
    P = np.array(pts, float)
    span = P.max(axis=0) - P.min(axis=0)
    if span[0] < 25 and span[1] < 25:
        return beam_guide(im)
    mean = P.mean(axis=0)
    C = np.cov(P.T)
    w, v = np.linalg.eigh(C)
    d = v[:, int(np.argmax(w))]
    if (mean[0] - PIVOT_X) * d[0] + (mean[1] - PIVOT_Y) * d[1] < 0:
        d = -d
    u = P[:, 0] - PIVOT_X
    if abs(d[0]) > abs(d[1]) * 0.9:
        if len(P) >= 7:
            coef = _fit_quad(P[:, 0], P[:, 1])
        else:
            # A short arc cannot pin down the curvature; use the measured
            # ballistic constant and fit the launch angle only.
            coef = _k_to_x(_fit_kquad(u, P[:, 1] - PIVOT_Y))
            if coef is None:
                coef = _fit_quad(P[:, 0], P[:, 1])
        model = ("y_of_x", coef) if coef is not None else None
    else:
        coef = _fit_quad(P[:, 1], P[:, 0])
        model = ("x_of_y", coef) if coef is not None else None
    proj = (P[:, 0] - PIVOT_X) * d[0] + (P[:, 1] - PIVOT_Y) * d[1]
    far = tuple(float(q) for q in P[int(np.argmax(proj))])
    return mean, d, nb if nb >= 3 else len(pts), model, far, P

def trajectory_error(gd, pt):
    """Signed steering error of a screen point against the guide trajectory,
    in pixels: positive means the trajectory must move right (hold right)."""
    mean, d, cnt, model, far = gd[:5]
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

def guide_alpha(gd):
    """Launch angle of the guide in degrees from vertical (+ = right of
    straight down), from the dot set fit to the ballistic family
    y - PIVOT_Y = m*u + (K/2)(1+m^2)*u^2 with u = x - PIVOT_X, m = cot(alpha),
    K = GUIDE_K, sign fixed by the side of the dots.  Returns
    (alpha_deg, rms_px, ndots) or None (fewer than 4 dots or rms > 2.5 px).

    The dot-cloud eigenvector (gdeg) is the chord of the arc, not the launch
    tangent: at qa_final flip-13494 the chord read 44.8 deg while the dots fit
    the family at 60.8 deg (rms 0.4 px); at flip-13512 the family angle 23.4
    deg predicts the free-fit error +56.4 px, the logged value (+56.4 px), and
    the fired guide at flip-13578 (33.2 deg) is 0.5 deg from the solved angle
    of its target (33.74 deg, err 1.8 px).  The family angle moves the aim
    straight to the target instead of probing it in px steps."""
    if gd is None or len(gd) < 6 or gd[5] is None:
        return None
    pts = gd[5]
    if len(pts) < 3:
        return None
    P = np.asarray(pts, float)
    # Fit only the first arc from the launcher.  The dots of a bounced guide
    # are on a second parabola: qb_final flip-2190 had 10 dots on the first
    # arc and 2 bounce dots ((1603,291),(1619,305), a 138 px gap) and the
    # mixed set fit 87.3 deg instead of the arc's own angle, which reversed
    # the hold direction near the horizontal limit.
    r2 = (P[:, 0] - PIVOT_X) ** 2 + (P[:, 1] - PIVOT_Y) ** 2
    Q = P[np.argsort(r2)]
    keep = [0]
    for i in range(1, len(Q)):
        if math.hypot(Q[i, 0] - Q[keep[-1], 0], Q[i, 1] - Q[keep[-1], 1]) > 45.0:
            break
        keep.append(i)
    P = Q[keep]
    if len(P) < 3:
        return None
    u = P[:, 0] - PIVOT_X
    v = P[:, 1] - PIVOT_Y
    sgn = 1.0 if (float(u.mean()) + float(u[int(np.argmax(np.abs(u)))]) ) >= 0 else -1.0
    al = np.arange(0.2, 89.0, 0.05) * sgn
    s = np.sin(np.radians(al))
    c = np.cos(np.radians(al))
    res = (c / s)[:, None] * u[None, :] + (GUIDE_K / (2.0 * s * s))[:, None] * (u[None, :] ** 2) - v[None, :]
    score = np.sum(np.minimum(res * res, 25.0), axis=1)
    i = int(np.argmin(score))
    rms = math.sqrt(float(score[i]) / len(u))
    if rms > 2.5:
        return None
    return float(al[i]), rms, len(P)

def beam_alpha(gd):
    """Launch angle of the continuous SUPER GUIDE beam in degrees from
    vertical (+ = right of straight down).  The beam is the true ballistic
    path from the muzzle tip, which sits BEAM_R px from the pivot along the
    aim direction: v = m*u + (K/2)(1+m^2)u^2 - K*r*u*sqrt(1+m^2) + (K/2)r^2
    with u = x - PIVOT_X, v = y - PIVOT_Y, m = cot(alpha).  The pivot-origin
    family of guide_alpha fits the short dot chains but leaves a 3.2 px rms
    on a 600 px beam (qb_final flip-8400: pivot fit rms 3.24, alpha 39.9;
    muzzle-origin fit rms 1.17, alpha 36.35; flip-13884: 0.80, 49.8).
    Returns (alpha, rms, npoints) or None."""
    if gd is None or len(gd) < 6 or gd[5] is None:
        return None
    P = gd[5]
    if len(P) < 3:
        return None
    # Fit only the first arc from the launcher (the guide_alpha trim): a dot
    # chain can include bounce dots, which lie on a second parabola.
    r2 = (P[:, 0] - PIVOT_X) ** 2 + (P[:, 1] - PIVOT_Y) ** 2
    Q = P[np.argsort(r2)]
    keep = [0]
    for i in range(1, len(Q)):
        if math.hypot(Q[i, 0] - Q[keep[-1], 0], Q[i, 1] - Q[keep[-1], 1]) > 45.0:
            break
        keep.append(i)
    P = Q[keep]
    if len(P) < 3:
        return None
    u = P[:, 0] - PIVOT_X
    v = P[:, 1] - PIVOT_Y
    # Only the side of the pivot that holds the beam: the muzzle-origin family
    # is nearly degenerate (a right-side alpha fits a left-side beam, as
    # needed_alpha_beam notes).  Without the side gate qd_final2 flip 13038
    # (beam chord -63.6 deg) fit alpha +66.7 deg (rms 2.0) while the target
    # needed -71.6 deg, so delta = -138.3 deg drove two 400 ms holds left.
    sgn = 1.0 if (float(u.mean()) + float(u[int(np.argmax(np.abs(u)))]) ) >= 0 else -1.0
    al = np.arange(0.2, 89.0, 0.05) * sgn
    s = np.sin(np.radians(al))
    c = np.cos(np.radians(al))
    m = c / s
    res = (m[:, None] * u[None, :] + (GUIDE_K / 2.0) * (1.0 + m * m)[:, None] * (u[None, :] ** 2)
           - GUIDE_K * BEAM_R * u[None, :] / s[:, None] + (GUIDE_K / 2.0) * BEAM_R * BEAM_R - v[None, :])
    score = np.sum(np.minimum(res * res, 25.0), axis=1)
    i = int(np.argmin(score))
    # (qf) The chain can hold small background bits beside real guide dots
    # (qe_final flip-5668: (1027,419) -14 px and (1032,442) +33 px off the
    # arc).  With the small guide dots added (see guide_line) the rms over
    # ALL points crossed the 3.5 px gate and the angle went None (8 of 60
    # (qf) The chain can hold small background bits beside real guide dots
    # (qe_final flip-5668: (1027,419) -14 px and (1032,442) +33 px off the
    # arc).  With the small guide dots added (see guide_line) the rms over
    # ALL points crossed the 3.5 px gate and the angle went None (8 of 60
    # sampled qe_final frames).  Score the fit on its inliers (<= 6 px).
    ra = np.abs(res[i])
    inl = ra <= 6.0
    if int(inl.sum()) < 3 or int(inl.sum()) * 5 < len(u) * 2:
        return None
    rms = math.sqrt(float(np.mean(res[i][inl] ** 2)))
    if rms > 4.0:
        return None
    return float(al[i]), rms, int(inl.sum())

def needed_alpha_beam(pt):
    """Launch angle whose muzzle-origin trajectory (the beam_alpha model)
    passes through pt, or None when the point is out of the family.  Only
    the side of the pivot that holds pt is searched: the muzzle-origin family
    is nearly degenerate (a left-side alpha can pass within 3 px of a
    right-side point: qb_final flip-8850 far (1414,285) matched -15.2 deg
    against the beam's 60.9 deg)."""
    u = pt[0] - PIVOT_X
    dy = pt[1] - PIVOT_Y
    if abs(u) < 8.0 or dy < 4.0:
        return None
    al = np.arange(0.05, 89.0, 0.05) if u > 0 else np.arange(-89.0, -0.05, 0.05)
    s = np.sin(np.radians(al))
    c = np.cos(np.radians(al))
    m = c / s
    res = (m * u + (GUIDE_K / 2.0) * (1.0 + m * m) * u * u
           - GUIDE_K * BEAM_R * u / s + (GUIDE_K / 2.0) * BEAM_R * BEAM_R - dy)
    i = int(np.argmin(np.abs(res)))
    if abs(float(res[i])) > 3.0:
        return None
    return float(al[i])

def needed_alpha(pt):
    """Launch angle (deg from vertical) whose ballistics pass through pt:
    dy = m*u + (K/2)(1+m^2)*u^2 with m = cot(alpha), K = GUIDE_K.  None when
    the point is under the pivot, on its vertical, or outside the family."""
    u = pt[0] - PIVOT_X
    dy = pt[1] - PIVOT_Y
    if abs(u) < 8.0 or dy < 4.0:
        return None
    disc = 1.0 + 2.0 * GUIDE_K * dy - (GUIDE_K * u) ** 2
    if disc <= 0.0:
        return None
    m = (math.sqrt(disc) - 1.0) / (GUIDE_K * u)
    if (m > 0.0) != (u > 0.0):
        # disc < 1: the point lies above the horizontal-launch parabola
        # (e.g. the top-corner pegs (1576,188), (1636,220) on levels 3-4), so
        # no launch angle on that side passes through it directly.  Callers
        # fall back to the px formula there.
        return None
    # m = cot(alpha) has the sign of u; alpha = atan(1/m) is negative on the
    # left side (atan2(1, m) returned 152.8 deg for a left target at -27.2 deg).
    return math.degrees(math.atan(1.0 / m))

def pink_dots(im):
    """Detect the pink/magenta first dots of the SUPER GUIDE.  The guide
    starts magenta and turns blue; the blue dots vanish over the bright sky
    and the top bar, so a near-horizontal aim at a top-corner peg loses the
    blue guide line.  Returns the dot chain ordered from the launcher, or
    None.

    Evidence: px_final/flip-7224.png..flip-7260.png (right limit: 8 magenta
    dots, 13-16 px squares along the top bar), flip-7656.png..flip-7674.png
    (left limit), flip-7788.png (left top peg); flight frames have none
    (flip-7440.png..flip-7488.png, flip-7800.png..flip-7854.png)."""
    R = im[:, :, 0].astype(np.int16)
    G = im[:, :, 1].astype(np.int16)
    B = im[:, :, 2].astype(np.int16)
    m = (R > 150) & (G < 175) & (B > 220) & ((R - G) > 45) & ((B - G) > 90)
    m[:8, :] = False; m[380:, :] = False
    m[:, :540] = False; m[:, 1700:] = False
    m[:130, 930:1200] = False
    pts = []
    for n, x, y, x0, y0, x1, y1 in components(m, 8):
        w = x1 - x0 + 1; h = y1 - y0 + 1
        if 80 <= n <= 300 and 9 <= w <= 24 and 9 <= h <= 24:
            pts.append((float(x), float(y)))
    if not pts:
        return None
    pts.sort(key=lambda p: (p[0] - PIVOT_X) ** 2 + (p[1] - PIVOT_Y) ** 2)
    chain = []
    for p in pts:
        if not chain:
            r = math.hypot(p[0] - PIVOT_X, p[1] - PIVOT_Y)
            if 60.0 <= r <= 330.0:
                chain.append(p)
            continue
        d = math.hypot(p[0] - chain[-1][0], p[1] - chain[-1][1])
        if 12.0 <= d <= 32.0:
            chain.append(p)
        elif d > 60.0:
            break   # the next group is the faded end of the guide or a trail
    return chain if len(chain) >= 2 else None

def pink_reading(chain, peg):
    """Top-bar aim reading from the pink guide chain: fit y(x) through the
    chain and compare the predicted height at the peg's x with the peg's y.
    Returns (err, gdeg, cnt) or None.  Positive err asks for a hold right.

    Only near-horizontal chains (the top-bar regime) are trusted: the fit of
    8 dots in flip-7224..7260 predicted y(1640) = 99..102 five frames in a
    row, while a short steep chain extrapolates badly (flip-7290: 3 dots)."""
    if chain is None or len(chain) < 6:
        return None
    P = np.array(chain, float)
    xs = P[:, 0]; ys = P[:, 1]
    side = 1.0 if peg[0] >= PIVOT_X else -1.0
    dx = xs[-1] - xs[0]; dy = ys[-1] - ys[0]
    # Only the near-horizontal top-bar chain is trusted.  A steeper chain
    # extrapolates badly and disagreed with the direct fit by 50 px on the
    # same aim (pz_final_controller.log flip 5736 direct -15.7 vs flip 5742
    # pink -65.4); the verified frames are dx*side 145..153, |dy| 5..48.
    if dx * side < 90.0 or abs(dy) > abs(dx) * 0.45:
        return None
    if ys[0] > 85.0:
        return None
    c = np.polyfit(xs, ys, 2)
    yp = float(np.polyval(c, peg[0]))
    err = (yp - peg[1]) * side
    gdeg = math.degrees(math.atan2(chain[0][0] - PIVOT_X, chain[0][1] - PIVOT_Y))
    return err, gdeg, len(chain)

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

def brick_pegs(im):
    """Orange brick pegs of level 1-02 "Behold: Bricks!".

    A brick is a 32x26 px square with a bright orange face (255,131,31 /
    255,123,22), a cream highlight and a dark red border; the circular
    orange pegs are smaller (33 px) with a red-orange ring and an
    orange-yellow face (245,166,44), so the bright orange face separates the
    two (qc_final flip 3222: 14 orange bricks on the rails, none on the
    grid board of level 1).  A hit brick turns beige (239,192,151) and drops
    out.  The old controller tracked only the circular orange pegs, so it
    never aimed at the orange bricks: qc_final cleared the 9 circular orange
    pegs on level 2 but left 2 orange bricks (559,300) and (1574,368) on the
    board, fired the free balls and got TRY AGAIN (flip 5844)."""
    R = im[:, :, 0].astype(np.int16)
    G = im[:, :, 1].astype(np.int16)
    B = im[:, :, 2].astype(np.int16)
    m = (R > 230) & (G > 95) & (G < 150) & (B < 85) & ((R - G) > 90) & ((R - B) > 150)
    m[:110, :] = False; m[940:, :] = False; m[:, :505] = False; m[:, 1700:] = False
    m[:260, 850:1400] = False
    out = []
    for n, x, y, x0, y0, x1, y1 in components(m, 30):
        w = x1 - x0 + 1; h = y1 - y0 + 1
        if n < 120 or w < 16 or h < 16 or w > 64 or h > 64:
            continue
        out.append((int(round((x0 + x1) / 2.0 / 2.0)) * 2, int(round((y0 + y1) / 2.0 / 2.0)) * 2))
    return out

def bucket_center(im, default=None):
    """x centre of the EXTRA BALL bucket (the light-blue water surface of the
    hat that slides along the bottom, y 1020..1080; sample (90,164,231)).
    Returns default when no bucket is visible."""
    sub = im[1020:1080, 480:1680].astype(np.int16)
    R = sub[:, :, 0]; G = sub[:, :, 1]; B = sub[:, :, 2]
    m = (B > 195) & (G > 140) & (G < 205) & (R > 50) & (R < 135)
    cols = m.sum(axis=0)
    xs = np.nonzero(cols >= 8)[0]
    if len(xs) == 0:
        return default
    return (int(xs[0]) + int(xs[-1])) / 2.0 + 480.0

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
    # Both result screens have the yellow final-score plaque and the two blue
    # button bars.  The banner tells them apart: VICTORY is one 7-letter word
    # whose white letters span x 860..1364 and end at y 216 (qb_final flip
    # 3132); TRY AGAIN is two words over a wider arc, x 606..1394, and the
    # letters reach y 252..263 (qc_final flip 5844).  The progress-map
    # checkmark (node 1, green) stays on EVERY result screen once the first
    # level is cleared, so the old checkmark test labelled TRY AGAIN as
    # VICTORY and pressed Cross (RETRY) as if it were NEXT (qc_final flip
    # 5844/10392/13776 all read VICTORY, as did qb).
    if not result_screen(im):
        return False
    reg = im[40:280, 450:1550]
    R = reg[:, :, 0].astype(np.int16)
    G = reg[:, :, 1].astype(np.int16)
    B = reg[:, :, 2].astype(np.int16)
    w = (R > 205) & (G > 205) & (B > 205)
    xs = np.nonzero(w.any(axis=0))[0]
    if len(xs) == 0:
        return False
    span = int(xs[-1] - xs[0])
    below = int(w[185:240, :].sum())
    return span < 640 and below == 0

def prompt_bubble(im):
    reg = im[380:700, 700:1350]
    R = reg[:, :, 0].astype(np.int16)
    G = reg[:, :, 1].astype(np.int16)
    B = reg[:, :, 2].astype(np.int16)
    cyan = ((R > 150) & (R < 235) & (G > 200) & (B > 210) & ((B - R) > 10)).mean()
    return float(cyan) > 0.5

def hint_overlay(im):
    """Mid-level tutorial hint card: "TAP LEFT BUTTON, RIGHT BUTTON, L1 OR R1
    TO AIM IN SMALL STEPS ... OK" with a gamepad diagram and a yellow OK
    button.  The card dims the whole board: peg detection reads 0/0 and the
    guide reads absent, so the flight loop just nudged until the run timed
    out (qa_final flip 14106..15660 on level 4 after shot 2; qb_final flip
    8580..12270 on level 3 after shot 2, where the card shows while the
    shot resolves at pegs 18/39).  Cross is the OK button.  The yellow OK
    button (bottom right) plus the grey gamepad (bottom left) is unique to
    this card: 0.129 / 0.236 vs 0.003 / 0.056 on a normal board."""
    reg = im[880:1000, 1380:1560].astype(np.int16)
    y = (reg[:, :, 0] > 200) & (reg[:, :, 1] > 170) & (reg[:, :, 2] < 120)
    if float(y.mean()) <= 0.05:
        return False
    reg2 = im[720:1000, 250:850].astype(np.int16)
    g = ((np.abs(reg2[:, :, 0] - reg2[:, :, 1]) < 25)
         & (np.abs(reg2[:, :, 1] - reg2[:, :, 2]) < 25)
         & (reg2[:, :, 0] > 40) & (reg2[:, :, 0] < 160))
    return float(g.mean()) > 0.15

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

def aim_point(peg, misses, orange=None, blue=None, im=None, bricks=None):
    """Return the screen point whose guide trajectory should be aimed at.

    A peg hidden behind the rails cannot be hit by a direct line from the
    launcher: the ball hits the rail blocks first (level 2's last orange pegs
    sit under the left and right rails).  After two direct misses, try
    reachable points that can deflect the ball into the pocket: the unblocked
    blue pegs nearest the orange peg (hitting one beside the peg can bounce
    the ball into it), then points inside the open center gap so the ball
    drops into the lower bowl and ricochets."""
    m = misses.get(peg, 0) if misses else 0
    if bricks and any(abs(peg[0] - bx) <= 8 and abs(peg[1] - by) <= 8 for bx, by in bricks):
        # A brick sits on the rail and is hit only by a direct line.
        return peg, "direct"
    if m < 2 or peg[1] < 500:
        # Only pegs in the lower pockets (y >= 500, under the rails) use the
        # blue/gap ricochet fallback.  Open-air pegs on level 1 (e.g.
        # (1028,412), (1620,404)) were sent to the gap aim after two misses
        # and five gap shots never reached them (qa_final flip 6426, 10062).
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


def choose_target(orange, blue, px, py, limit_deg, misses=None, prefer=None, rail=None, side=None, blocked=None, cur=None, bricks=None):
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
        if blocked:
            # The guide ended before this peg (another peg or a rail stops the
            # ball first): prefer a peg the guide actually reaches.
            pen += 110 * blocked.get((ox, oy), 0)
        is_brick = bool(bricks) and any(abs(ox - bx) <= 8 and abs(oy - by) <= 8 for bx, by in bricks)
        rail_hit = rail is not None and ray_blocked(rail, (ox, oy)) and not is_brick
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
            if cur is not None:
                # (qc) Prefer a target near the current aim: every 10 deg of
                # aim travel is a 300 ms hold plus two captured frames (0.89 s).
                score -= min(abs(ang - cur), 90.0) * 0.5
            if prefer is not None and abs(ox - prefer[0]) <= 8 and abs(oy - prefer[1]) <= 8:
                # sticky target: do not flip between pegs on detection noise,
                # but a target that was already missed loses its bonus.
                score += 150 if not (misses and misses.get((ox, oy), 0)) else 60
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
    result_win_since = 0.0

    flight_probe_aim = None
    flight_probe_time = 0.0
    flight_probe_dir = None
    flight_probe_done = False
    guide_mode = False
    shot_absent = False
    last_fire_time = 0.0
    last_cross_time = 0.0
    victory_seen = 0.0
    victory_pressed = False
    result_win = False
    peg_track = {}
    rail_cache = None
    misses = {}
    blk = {}
    fired_target = None
    settled_ex = None
    prev_ex = None
    prev_abs_ex = None
    ex_at_hold = 0.0
    action_iter = 0
    prev_frame_now = None
    frame_iter = 0
    hold_tap_ms = 50
    flip_ms = 77.0
    # Ballistic-angle aim (qb): hold_alpha_from is the guide angle at the last
    # hold, so the next frame can tell a stale frame from a moved aim.
    hold_alpha_from = None
    gcur = None
    gprev = None
    coast_until = 0.0
    blk_streak = 0
    probe_i = -1
    err_hist = []
    rate_fails = 0
    no_guide_since = None
    no_orange_since = None
    free_ball_dir = 1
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
            frame_iter += 1
            if prev_frame_now is not None and now > prev_frame_now:
                # A stick hold shorter than one guest flip is read at most
                # once, so it moves the aim by about one read (2-4 deg)
                # instead of two (6-7 deg).  The pad is read once per flip.
                flip_ms = (now - prev_frame_now) * 1000.0 / FLIP_EVERY
                hold_tap_ms = int(max(30, min(90, flip_ms * 0.65)))
            prev_frame_now = now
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
            bricks_now = []
            if 300 < opx < 60000 or phase in ("aim", "flight", "win", "dismiss"):
                raw_orange, raw_blue = grid_pegs(im, om, blue_mask(im))
                bricks_now = brick_pegs(im)
                raw_orange = raw_orange + bricks_now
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
                        result_win_since = now
                        if fired_target is not None:
                            if fired_target in orange:
                                misses[fired_target] = misses.get(fired_target, 0) + 1
                                print(f"flip {n}: target {fired_target} missed (count {misses[fired_target]})", flush=True)
                            else:
                                misses.pop(fired_target, None)
                            fired_target = None
                        print(f"flip {n}: {label} screen fading in ({now-t0:.1f}s) -> wait then Cross {'NEXT' if is_win else 'RETRY'}", flush=True)
                    if now - victory_seen > 1.2:
                        vw = victory_screen(im)
                        if vw != result_win:
                            # The banner fades in: a fading TRY AGAIN read as
                            # VICTORY at qd_final flip 3366 and qd_final2 flip
                            # 11046, and a fading VICTORY as TRY AGAIN at
                            # qe_final flip 11800.  Press only after the verdict
                            # has been the same for 0.6 s.
                            result_win = vw
                            result_win_since = now
                    if (not victory_pressed and now - victory_seen > 1.5 and result_screen(im)
                            and now - result_win_since > 0.6):
                        rl = "VICTORY" if result_win else "TRY AGAIN"
                        print(f"flip {n}: {rl} -> Cross {'NEXT' if result_win else 'RETRY'} ({now-t0:.1f}s)", flush=True)
                        ctl(["+0:4000", "+300:0"])
                        victory_pressed = True
                        last_tap = now
                    continue
                if hint_overlay(im):
                    # The tutorial lesson card waits for its own input before OK
                    # (Cross) does anything: "TAP LEFT BUTTON, RIGHT BUTTON, L1
                    # OR R1 TO AIM IN SMALL STEPS" and "HOLD L2 OR R2 WHILE
                    # AIMING FOR BETTER PRECISION".  A bare Cross left the card
                    # up for 20+ s (qb_final flip 13050..13362); R1 + d-pad
                    # right + Cross dismissed the first card and L2/R2 held with
                    # the stick + Cross dismissed the second (live test on the
                    # same run, flip 13200 and 13700).  Send both demos, then
                    # Cross; the loaded ball fires on the Cross.
                    if now - last_action_time > 1.5:
                        print(f"flip {n}: tutorial hint card ({phase}) -> lesson demo + Cross OK pegs={len(orange)}/{len(blue)}", flush=True)
                        ctl(["+0:400", "+150:0", "+350:800", "+500:0", "+700:80", "+850:0",
                             "+1000:20", "+1150:0",
                             "+1300:0:0:128", "+1500:100:0:128", "+1700:0:128:128",
                             "+1900:0:255:128", "+2100:200:255:128", "+2300:0:128:128",
                             "+2500:4000", "+2800:0"])
                        last_action_time = now; last_hold_dur = 0
                        action_flip = n; hold_until = now + 1.2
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
                    blk = {}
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
                if PROBE:
                    # (qg) Aim-lattice probe: center the aim on the middle of
                    # the board (where the guide reads), then one input per
                    # step, reading the guide after each (see _PROBE_PLAN).
                    gdp = guide_line(im)
                    chp = math.degrees(math.atan2(gdp[1][0], gdp[1][1])) if gdp is not None else None
                    gap = beam_alpha(gdp) if gdp is not None else None
                    ap = gap[0] if gap is not None else None
                    if probe_i < 0:
                        if ap is not None and abs(ap) <= 30.0:
                            print(f"flip {n}: probe centered alpha={ap:.2f} dots={0 if gdp is None else gdp[2]}", flush=True)
                            probe_i = 0
                            continue
                        if ap is not None:
                            dur = 300 if abs(ap) > 60.0 else 190
                            ctl(["+0:0:255:128" if ap < 0 else "+0:0:0:128", f"+{dur}:0:128:128"])
                            print(f"flip {n}: probe center from alpha={ap:.2f} -> hold {'right' if ap < 0 else 'left'} {dur}ms", flush=True)
                        else:
                            ctl(["+0:0:255:128", "+300:0:128:128"])
                            print(f"flip {n}: probe center alpha=None -> hold right 300ms dots={0 if gdp is None else gdp[2]}", flush=True)
                        action_flip = n; hold_until = now + 1.3
                        continue
                    if probe_i > 0:
                        lbl = _PROBE_PLAN[probe_i - 1][0]
                        print(f"flip {n}: probe after {lbl}: alpha={ap if ap is None else round(ap, 2)} chord={chp if chp is None else round(chp, 2)} dots={0 if gdp is None else gdp[2]}", flush=True)
                    if probe_i >= len(_PROBE_PLAN):
                        print(f"probe done alpha={ap} chord={chp}", flush=True)
                        break
                    lbl, lines, wait = _PROBE_PLAN[probe_i]
                    if lines:
                        ctl(lines)
                    action_flip = n; hold_until = now + wait; probe_i += 1
                    continue
                # A single frame with no orange peg is usually a hit animation
                # covering the last peg, not a clear; wait for the game's result
                # screen (plaque + bottom buttons) instead.
                gd = guide_line(im)
                if gd is not None and gd[2] < 3:
                    gd = None   # pink-only fit: handled by the top-band path
                pg = pink_dots(im)
                if gd is not None or pg is not None:
                    guide_mode = True
                if guide_mode:
                    if not orange:
                        # Zero orange pegs with a ball still loaded: the
                        # tutorial puts up a modal banner and waits for Cross
                        # for each remaining free ball, and the guide stays
                        # hidden until the stick moves.  Each Cross launches
                        # one free ball, so the next Cross must wait for that
                        # ball's flight and tally: pressing every 1.5 s while
                        # the ball was still in the air skipped the VICTORY
                        # screen on level 2 (qa_try4 flip 8562..8718 crossed
                        # straight into the next level's loader, flip-8724.png).
                        # The pz run waited 2-3 s then 7-9 s per free ball and
                        # kept VICTORY.  Do not press while the yellow score
                        # plaque is fading in either.
                        if no_orange_since is None:
                            no_orange_since = now
                        elif (now - no_orange_since > 3.0 and now - last_cross_time > 6.0
                                and now - last_action_time > 0.6
                                and not bottom_buttons(im)
                                and yellow_frac(im, 870, 1380, 280, 450) < 0.10):
                            # (qd) Each free ball fires at the current aim.  The
                            # EXTRA BALL bucket slides along the bottom (x 508..
                            # 1363, centre (90,164,231) water surface) and a
                            # near-vertical aim drops the free ball straight
                            # into it: qc_final level 3's free balls at aim
                            # -14..+3 deg returned to the bucket 9 times of 17
                            # (frames 8448..10278: projectiles fall through the
                            # middle).  Aim the free ball to the side away from
                            # the bucket in deliberate holds first, and fire only
                            # when the guide is clear of the bucket's column.
                            bx = bucket_center(im, PIVOT_X)
                            fg = math.degrees(math.atan2(gd[1][0], gd[1][1])) if gd is not None else None
                            fside = -1 if bx > PIVOT_X else 1
                            ftarget = 78.0 * fside
                            if fg is not None and abs(fg - ftarget) > 15.0:
                                # One hold toward the side, by the measured
                                # response table (about 13 deg / 300 ms hold,
                                # 30 deg / 400 ms).
                                fdelta = ftarget - fg
                                fval = 255 if fdelta > 0 else 0
                                ad = abs(fdelta) * 0.75
                                if ad > 24:
                                    fdur = 400
                                elif ad > 6.3:
                                    fdur = 300
                                elif ad > 3.6:
                                    fdur = 250
                                elif ad > 1.6:
                                    fdur = 190
                                else:
                                    fdur = 110
                                print(f"flip {n}: free ball aim {fg:+.1f} deg near bucket x={bx:.0f} -> hold {'right' if fval else 'left'} {fdur}ms toward {ftarget:+.0f} pegs={len(orange)}/{len(blue)}", flush=True)
                                ctl([f"+0:0:{fval}:128", f"+{fdur}:0:128:128"])
                                action_flip = n; hold_until = now + max(fdur / 1000.0 + 0.12, 0.28)
                                last_action_time = now; last_hold_dur = fdur
                                continue
                            print(f"flip {n}: no orange -> free ball aim {('%.1f' % fg) if fg is not None else '?'} deg away from bucket x={bx:.0f} + Cross pegs={len(orange)}/{len(blue)}", flush=True)
                            ctl(["+0:0:128:128", "+30:4000", "+300:0"])
                            action_flip = n; hold_until = now + 1.0
                            last_action_time = now; last_hold_dur = 0
                            last_cross_time = now
                            no_orange_since = now
                        continue
                    rail = rail_cache if rail_cache is not None else rail_mask(im)
                    aim_side = None
                    if gd is not None:
                        aim_side = 1 if gd[1][0] >= 0 else -1
                    elif pg is not None:
                        aim_side = 1 if pg[-1][0] >= PIVOT_X else -1
                    has_read = False
                    if gd is not None:
                        has_read = True
                    elif orange and pg is not None:
                        # Pink-only guide (top bar): usable only for a top-row
                        # peg whose chain is in the near-horizontal regime.
                        _t, _peg, _why = choose_target(orange, blue, PIVOT_X, PIVOT_Y, 103.0, misses, last_target, rail, aim_side, blk)
                        has_read = _peg is not None and _peg[1] < 230 and pink_reading(pg, _peg) is not None
                    if not has_read:
                        # The guide dots are additive and nearly invisible over
                        # the bright sky, so a near-horizontal aim at a top
                        # corner peg loses its blue guide line.  Wait, then nudge.
                        if no_guide_since is None:
                            no_guide_since = now
                        if now - no_guide_since > 1.0 and now - last_action_time > 0.5:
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
                            # A near-vertical aim (~0-10 deg) also loses its guide
                            # (1-2 dots only): a 350 ms nudge moved +33 deg there
                            # (qb_t3 flip-2142, aim 4.7 -> 38.3, then 40 flips to
                            # come back).  First nudge is long enough to leave the
                            # left limit the goal-panel press parks the aim at;
                            # the rest are short (about 3-5 deg).
                            ndur = 300 if absent_nudges == 0 else 150
                            print(f"flip {n}: guide absent -> nudge {'left' if val == 0 else 'right'} #{absent_nudges+1} {ndur}ms", flush=True)
                            ctl([f"+0:0:{val}:128", f"+{ndur}:0:128:128"])
                            hold_dir = -hold_dir
                            absent_nudges += 1
                            last_action_time = now; last_hold_dur = ndur
                            hold_until = now + 0.5
                            action_flip = n
                            no_guide_since = now
                        continue
                    no_guide_since = None
                    absent_nudges = 0
                    cur_deg = None
                    if gd is not None:
                        cur_deg = math.degrees(math.atan2(gd[1][0], gd[1][1]))
                    target, tgt_peg, why = choose_target(orange, blue, PIVOT_X, PIVOT_Y, 103.0, misses, last_target, rail, aim_side, blk, cur_deg, bricks_now)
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
                    bank = "direct"
                    aim_pt = tgt_peg
                    gdeg = 0.0
                    cnt = 0
                    ex_raw = None
                    dvec = None
                    far = None
                    if tgt_peg[1] < 350:
                        # Top-band pegs: a direct guide can end on a blue peg
                        # below them and the free quadratic fit then predicts
                        # past the collision (flip-7404.png fired at 15.5 px
                        # and hit the blue peg).  Use the pink chain fit in
                        # the top-bar regime; if the blue guide is readable
                        # use it; otherwise push the aim toward the peg's side
                        # (the limit) until the chain shows.
                        pr = pink_reading(pg, tgt_peg) if pg is not None else None
                        if pr is not None:
                            ex_raw, gdeg, cnt = pr
                            bank = "pink"
                        elif gd is not None:
                            mean, d, gcnt, model, far = gd[:5]
                            cnt = gcnt
                            gdeg = math.degrees(math.atan2(d[0], d[1]))
                            ex_raw = trajectory_error(gd, tgt_peg)
                            bank = "direct"
                            dvec = d
                        else:
                            if now - last_action_time < 0.30 or now < big_gap_until:
                                continue
                            val = 255 if tgt_peg[0] >= PIVOT_X else 0
                            print(f"flip {n}: top peg {tgt_peg} no guide -> hold {'right' if val else 'left'} 300ms pegs={len(orange)}/{len(blue)}", flush=True)
                            ctl([f"+0:0:{val}:128", "+300:0:128:128"])
                            action_flip = n; hold_until = now + 0.32
                            last_action_time = now; last_hold_dur = 300
                            action_iter = frame_iter
                            hold_dir = 1 if val else -1
                            aim_attempts += 1
                            prev_ex = None; prev_abs_ex = None; settled_ex = None; err_hist = []
                            if aim_attempts >= MAX_AIM_HOLDS:
                                print(f"flip {n}: top peg aim cap {MAX_AIM_HOLDS} -> retarget", flush=True)
                                misses[tgt_peg] = misses.get(tgt_peg, 0) + 1
                                last_target = None
                                aim_attempts = 0
                            continue
                    else:
                        if gd is None:
                            continue
                        mean, d, cnt, model, far = gd[:5]
                        if cnt < 3:
                            continue
                        aim_pt, bank = aim_point(tgt_peg, misses, orange, blue, im, bricks=bricks_now)
                        ex_raw = trajectory_error(gd, aim_pt)
                        gdeg = math.degrees(math.atan2(d[0], d[1]))
                        dvec = d
                    alpha_now = None
                    need = None
                    delta = None
                    is_beam = False
                    path_kind = "px"
                    gprev = gcur
                    gcur = gdeg if gd is not None else None
                    if gd is not None and len(gd) >= 6 and bank != "pink":
                        is_beam = len(gd) >= 7 and gd[6]
                        # (qe) The ball leaves from the muzzle tip BEAM_R px from
                        # the pivot, so the muzzle-origin family is the physical
                        # one for dot chains too, not only for the continuous
                        # beam.  The pivot-origin fit is biased on steep short
                        # arcs: qe_final flip-4688 (7 dots) fit -23.2 deg rms
                        # 1.14 against the muzzle-origin -21.0 deg rms 1.27, and
                        # its chord (-16.7 deg) matches the muzzle model; the
                        # peg (984,620) needs -16.4 deg (muzzle) against -17.9
                        # (pivot), so shot 9 at -23.2 (pivot) went 4.6 deg left
                        # and missed (the level ran to TRY AGAIN at 730.3 s
                        # after 6 misses on that last peg).
                        ga = beam_alpha(gd)
                        if ga is not None:
                            alpha_now = ga[0]
                            path_kind = "beam" if is_beam else "family"
                            need = needed_alpha_beam(aim_pt)
                            if need is not None:
                                delta = need - alpha_now
                    elif bank == "pink":
                        path_kind = "pink"
                    if bank == "direct" and dvec is not None and not is_beam:
                        # The guide stops at its first collision; if its far
                        # dot is well short of the target, another peg or a
                        # rail takes the ball first (px_final flip-7404.png:
                        # fired at 15.5 px, hit the blue peg below the target).
                        # A SUPER GUIDE beam draws the bounce arc after the
                        # first peg too, so a beam target past the first peg
                        # is reachable: no blocked retarget there (qd_final
                        # flip 9984 first arc ended at the peg (1032,480)).
                        # (qf) Only when the far dot really sits on a peg or
                        # the top bar (guide_end_collision): a truncated chain
                        # is not an obstruction.
                        proj = (tgt_peg[0] - far[0]) * dvec[0] + (tgt_peg[1] - far[1]) * dvec[1]
                        if proj > 55.0 and not guide_end_collision(far, orange + blue):
                            blk_streak = 0
                        elif proj > 55.0 and blk.get(tgt_peg, 0) < 2 and blk_streak < 3:
                            blk[tgt_peg] = blk.get(tgt_peg, 0) + 1
                            blk_streak += 1
                            print(f"flip {n}: guide ends {proj:.0f}px before {tgt_peg} -> blocked, retarget", flush=True)
                            last_target = None
                            aim_attempts = 0
                            settled_ex = None
                            prev_ex = None
                            prev_abs_ex = None
                            err_hist = []
                            continue
                        if proj <= 55.0:
                            blk_streak = 0
                        elif blk.get(tgt_peg, 0) < 2:
                            # Three retargets in a row with no shot: every
                            # orange peg is behind another peg from this aim.
                            # Aim at this one anyway (the ball still hits the
                            # pegs at the guide end); the old loop burned 15-20
                            # frames per shot cycling through the same pegs
                            # (qb_test flip 1590..1716, 3210..3354).
                            blk[tgt_peg] = 2
                            print(f"flip {n}: guide ends {proj:.0f}px before {tgt_peg} -> all blocked, aim anyway", flush=True)
                    if last_target != tgt_peg:
                        last_target = tgt_peg
                        aim_attempts = 0
                        settled_ex = None
                        prev_ex = None
                        prev_abs_ex = None
                        err_hist = []
                    err_hist.append(ex_raw)
                    if len(err_hist) > 3:
                        err_hist.pop(0)
                    ex = float(np.median(err_hist))
                    last_err = ex
                    # Stable = at least two evaluations since the last hold,
                    # agreeing within 14 px; close_ok = the last hold was a
                    # fine one (<= 150 ms, about 17 px) and the previous
                    # frame was already near (<= 45 px).  Firing on a still-
                    # moving aim after a 350 ms swing missed the top-left peg:
                    # flip-7788.png read 0.8 px after the hold and the coast
                    # carried the path to (598,95) by flip-7794.png (hit the
                    # blue peg instead).
                    # Fire only on a reading that two consecutive captured
                    # frames agree on.  close_ok (one frame after a fine
                    # hold) fired at flip 5958 on err 3.2 px, but the 90 ms
                    # hold's second guest read stepped the aim on to -10.3 deg
                    # before the ball left: the ball passed 28 px right of
                    # (1028,412) (flip-5970.png) and missed.
                    stable = len(err_hist) >= 2 and (max(err_hist) - min(err_hist)) <= 8.0
                    close_ok = last_hold_dur <= 150 and prev_abs_ex is not None and prev_abs_ex <= 45.0
                    prev_abs_ex = abs(ex)
                    ok = stable
                    tgt_brick = any(abs(tgt_peg[0] - bx) <= 8 and abs(tgt_peg[1] - by) <= 8 for bx, by in bricks_now)
                    print(f"flip {n}: guide={gdeg:.1f} dots={cnt} target={tgt_peg} why={why}/{bank}{'/brick' if tgt_brick else ''} path={path_kind} err={ex:.1f}px (raw {ex_raw:.1f}) pegs={len(orange)}/{len(blue)} shots={shots}" + (f" a={alpha_now:.1f} need={need:.1f} d={delta:+.1f}" if alpha_now is not None and need is not None else ""), flush=True)
                    # The guide takes about two captured frames to show a
                    # stick hold.  Acting every frame stacks corrections and
                    # oscillates, so wait for the spacing and a stable error.
                    min_gap = 0.30
                    # After a hold, wait one full captured frame before acting
                    # on the reading: the frame that follows the hold command
                    # can still show the pre-hold aim (the old wall-clock gap
                    # held twice at 251.3/251.4 px, flip 1288/1296, and the two
                    # 350 ms holds swung the aim +-300 px).  A 3-dot guide fit
                    # is also noisy (+-2 deg), so the two-frame agreement in
                    # `stable` is required before firing.
                    # (qb) With the per-frame cost cut from ~500 ms to ~180 ms
                    # the hold is issued ~0.15 s after the frame.  Only a short
                    # hold (<= 110 ms, about 1.5 flips) has finished rotating
                    # by the time the next captured frame's state is sampled,
                    # so only that one may be acted on after one frame when
                    # its guide angle already moved.  A longer hold is still
                    # mid-rotation in that frame: qb_final flip 2196..2214
                    # accepted the partial move (-10.4 deg of a 250 ms left
                    # hold), held 190 ms right, and the left hold's tail then
                    # carried the aim back past the target (oscillation).
                    if last_hold_dur > 0:
                        waited = frame_iter - action_iter
                        moved = (alpha_now is not None and hold_alpha_from is not None
                                 and abs(alpha_now - hold_alpha_from) >= 1.0)
                        # (qd) A reading that already moved and is still (<= 1 deg
                        # between frames) is settled: act on it after one frame.
                        # Only the pre-hold frame (moved false) or a reading that
                        # is still coasting needs the second frame.
                        still = (gcur is not None and gprev is not None
                                 and abs(gcur - gprev) <= 1.0)
                        # (qf) A hold shows in the reading 1-2 captured frames
                        # later (qe2_final 7732 hold right -> 7740 still 62.2 ->
                        # 7744 78.2; 10228 -> 10236 still -50.0 -> 10244 -22.9).
                        # Acting at waited == 2 before the reading moved sent a
                        # second hold in the same direction (7772 and 7780 both
                        # right 250 ms) and doubled the step.  Wait for the
                        # move, or 3 frames for a hold that cannot move (aim
                        # already at its limit).
                        if hold_alpha_from is not None and alpha_now is not None and not moved and waited < 3:
                            continue
                        if waited < 2 and not (waited >= 1 and moved and (last_hold_dur <= 110 or still)):
                            continue
                    hold_alpha_from = None
                    if now - last_action_time < min_gap or now < big_gap_until:
                        continue
                    if prev_ex is not None and abs(ex - prev_ex) > 12.0:
                        prev_ex = ex
                        continue
                    prev_ex = ex
                    fire_now = False
                    if ok and abs(ex) <= 4.0 and cnt >= 3:
                        # A steady sub-4 px median on any guide (the median
                        # already spans 3 frames) is on target.
                        fire_now = True
                    elif ok and delta is not None and abs(delta) <= 1.2 and (abs(ex) <= 25.0 or abs(gdeg) < 25.0):
                        # Two consecutive frames agree (ok) and the ballistic
                        # family puts the trajectory within 1.2 deg of the
                        # target (about 6 px there); a 3-4 dot guide's px fit
                        # is too noisy to fire on alone.  (qc) A near-vertical
                        # guide (|gdeg| < 25 deg) is a short dot chain whose
                        # y(x) quadratic extrapolates badly: qc_final flip
                        # 9000..9096 read delta -0.1..-1.4 deg with ex 20-107 px
                        # and hit the 16-hold aim cap before firing anyway.
                        fire_now = True
                    elif ok and delta is not None and abs(delta) <= 2.2 and abs(ex) <= 14.0:
                        # Two frames agree on a near-target angle; the ball+peg
                        # contact radius is ~32 px (a 2 deg error is 11-18 px
                        # here), so one more hold would only risk overshoot.
                        fire_now = True
                    elif ok and abs(ex) <= 14.0 and cnt >= 5:
                        # One 90 ms stick step moves the aim ~17-20 px at the
                        # top of the board, so a +-10 px window is missed on
                        # most passes (pz_final_controller.log flip 5760..5820
                        # oscillated for 40 flips).  The ball+peg contact
                        # radius is ~32 px, so 14 px is still a hit.
                        fire_now = True
                    elif ok and abs(ex) <= 8.0 and abs(ex_raw) <= 10.0 and cnt >= 8:
                        # A long guide gives a trusted reading.  Fire on it
                        # at once: waiting one more frame to confirm the error
                        # let the aim drift on and turned a 4-6 hold shot into
                        # 20-30 holds (level 1 shot 9 took 29; px_test log).
                        fire_now = True
                    elif abs(ex) <= 10.0:
                        # Near-vertical guides show only 4-5 dots; the old
                        # cnt>=5 gate kept a -1.8 px settled aim from firing
                        # for 60 flips until it drifted (px_test flip 2622).
                        if delta is not None and abs(delta) <= 1.5:
                            # Ballistic angle agrees with the px reading.
                            fire_now = True
                        elif ok and settled_ex is not None and abs(ex - settled_ex) <= 12.0:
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
                    elif aim_attempts >= 10 and abs(ex) <= 16.0 and ok:
                        fire_now = True
                    elif aim_attempts >= MAX_AIM_HOLDS:
                        if abs(ex) > 20.0:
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
                        last_action_time = now; last_cross_time = now; last_hold_dur = 0; prev_ex = None
                        hold_alpha_from = None
                        hold_until = now + 0.25
                        no_guide_since = None
                        pre_counts = (len(orange), len(blue))
                        shots += 1
                        aim_attempts = 0
                        last_target = None
                        settled_ex = None
                        err_hist = []
                        fired_target = tgt_peg
                        blk = {}
                        blk_streak = 0
                        shot_absent = False
                        refires = 0
                        phase = "flight"
                        continue
                    # (qc) Coast guard: the aim keeps rotating after release.
                    # A hold issued while the reading still moves stacks the
                    # previous hold's tail: in the try2 run a 110 ms hold after
                    # a 300 ms hold moved 11.5 deg (flip 8652..8658) and the aim
                    # sat in a +-15 deg limit cycle on the last orange peg
                    # (flip 8004..8814, 3 aim caps, 3 misses).  Wait for a still
                    # reading (<= 1 deg between frames) for 1.2 s after a hold.
                    if (now < coast_until and gcur is not None and gprev is not None
                            and abs(gcur - gprev) > 1.0):
                        continue
                    # (qb) Hold length from the ballistic angle delta when the
                    # guide has a clean family fit: dur = |delta| / rate, so
                    # one hold lands on the target instead of 5-10 px probes.
                    # The old px formula (2.2 ms/px) is kept as the fallback.
                    fine = False
                    if delta is not None:
                        ad = abs(delta)
                        if ad <= 0.6:
                            # On target by angle but not stable yet: hold the
                            # aim (a hold here would move it off target).
                            continue
                        direction = "right" if delta > 0 else "left"
                        val = 255 if delta > 0 else 0
                        # Hold table from the measured aim response (probe run
                        # 2026-12-18, full stick from rest, hold -> aim change:
                        # 100 ms 1.7 deg, 250 ms 6.6 deg, 500 ms >= 44 deg; the
                        # aim accelerates while the stick stays held, so a 250 ms
                        # cap left 30 deg moves at 5 holds).  Holds stay <= 400 ms:
                        # a 1000 ms hold wrapped past the 86 deg aim limit to the
                        # other side of the launcher.
                        # (qf) A shorter table (70/100/120/180/250 ms) was tried
                        # in qf_final and made level 1 worse: 3 aim caps and TRY
                        # AGAIN at 302 s (the old table: 10 shots, 0 caps,
                        # VICTORY at 363.6 s).
                        # (qg) The stick steps 0.4-12.6 deg at random for the
                        # same 190 ms hold (probe runs qg_probe2/3: 2.7-4.6 deg
                        # unloaded, 0.4-0.9 deg under load, 12.6 deg stacked in
                        # qf2_final), so the last few degrees go to the game's
                        # own small-step buttons: D-pad right 0x20 / left 0x80,
                        # 0.15-0.3 deg per 70 ms tap and 0.8-1.05 deg per 600 ms
                        # hold (qg_probe2 base -3.85 -> -3.55 after two right
                        # taps; qg_probe3 -29.0 -> -27.8 after dpad-right
                        # 600 ms, -26.65 / -25.85 after L1 / R1 600 ms), a stable
                        # 1.6 deg/s.  Partial stick deflection is dead (lx 200,
                        # 160, 96, 56 for 150 ms moved the aim by 0.0 deg).
                        fine = ad <= FINE_MAX_DEG
                        if not fine:
                            ad *= 0.75
                            if ad <= 0.8:
                                dur = int(max(hold_tap_ms, 70))
                            elif ad <= 1.6:
                                dur = 110
                            elif ad <= 3.6:
                                dur = 190
                            elif ad <= 6.3:
                                dur = 250
                            elif ad <= 24.0:
                                dur = 300
                            else:
                                dur = 400
                        big_gap_until = 0.0
                    else:
                        direction = "right" if ex > 0 else "left"
                        val = 255 if ex > 0 else 0
                        # (qc) The px path (target outside the pivot-origin
                        # family, e.g. top-row pegs) used a 2.2 ms/px formula
                        # capped at 250 ms: a 467 px error got 250 ms holds that
                        # moved 2-9 deg each (qc_final flip 9222..9354: 10+
                        # holds for one swing); 282 of 582 holds in the run were
                        # px-path.  Use the measured hold table with |ex| in
                        # degrees at 8 px/deg (the old lengths, see above).
                        ad = abs(ex) / 8.0
                        fine = ad <= FINE_MAX_DEG
                        if not fine:
                            if ad <= 0.8:
                                dur = int(max(hold_tap_ms, 70))
                            elif ad <= 1.6:
                                dur = 110
                            elif ad <= 3.6:
                                dur = 190
                            elif ad <= 6.3:
                                dur = 250
                            elif ad <= 24.0:
                                dur = 300
                            else:
                                dur = 400
                        big_gap_until = now + 0.35 if abs(ex) > 200.0 else 0.0
                    delta_s = f" alpha={alpha_now:.1f} delta={delta:+.1f}" if delta is not None else ""
                    if fine:
                        # (qg) Small-step button hold: the aim turns at a steady
                        # FINE_DEG_S, so the duration is the angle still needed.
                        dur = int(max(150.0, min(3000.0, ad * 1000.0 / FINE_DEG_S)))
                        btn = 0x20 if direction == "right" else 0x80
                        print(f"flip {n}: hold fine {direction} btn={btn:#x} dur={dur}ms (err={ex:.1f}px){delta_s}", flush=True)
                        ctl([f"+0:{btn:x}:128:128", f"+{dur}:0:128:128"])
                        action_flip = n; hold_until = now + dur / 1000.0 + 0.15
                        coast_until = 0.0
                        val = 0 if btn == 0x80 else 1
                    else:
                        print(f"flip {n}: hold {direction} val={val} dur={dur}ms (err={ex:.1f}px){delta_s}", flush=True)
                        ctl([f"+0:0:{val}:128", f"+{dur}:0:128:128"])
                        action_flip = n; hold_until = now + max(dur / 1000.0 + 0.12, 0.28)
                        # (qd) The coast wait is for long holds: a 300 ms hold keeps
                        # rotating for 2-3 captured frames after release, a <= 190 ms
                        # hold stops within one frame (qc_final settle frames: 190 ms
                        # median 2, 250 ms 2-3, 300 ms 3, max 6).
                        coast_until = now + dur / 1000.0 + 1.2 if dur >= 250 else 0.0
                    last_action_time = now; last_hold_dur = dur; hold_dir = 1 if val else -1
                    hold_alpha_from = alpha_now
                    action_iter = frame_iter
                    ex_at_hold = ex
                    last_hold_dur = dur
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
                pg = pink_dots(im)
                pink_only = gd is None and pg is not None and len(pg) >= 5
                if gd is None and not pink_only:
                    shot_absent = True
                    if no_guide_since is None:
                        no_guide_since = now
                    if (now - no_guide_since > 2.0
                            and now - last_action_time > 1.5
                            and now - fire_time > 8.0):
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
                if gd is not None:
                    mean, d, cnt, model, far = gd[:5]
                    gdeg = math.degrees(math.atan2(d[0], d[1]))
                else:
                    # The next ball's guide sits along the top bar and only
                    # its pink dots are visible (flip-7224.png).
                    cnt = len(pg)
                    gdeg = math.degrees(math.atan2(pg[0][0] - PIVOT_X, pg[0][1] - PIVOT_Y))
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

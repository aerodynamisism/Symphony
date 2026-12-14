#!/usr/bin/env bash
# Reference probe: run the ORIGINAL game in shadPS4 with no window on the user's
# desktop, capture what the emulator presented, and print a numeric frame diff
# against this port's own frames (out/frames/current), measured with the same colour
# measure on both sides (tools/frame_compare.py).
#
# Everything is discovered from what is on disk:
#   binary    --shadps4 PATH | $SHADPS4_BIN | a build of this project's shadPS4
#             checkout (work/shadps4-build/shadps4, third_party/refs/shadPS4/
#             build*/shadps4) | shadps4 on PATH. With --build the checkout is
#             patched (tools/shadps4-softvk.patch), configured and compiled.
#   display   --display :N | a private Xvfb (on PATH, or one a previous reference
#             run provisioned under build-native/refemu) started on a free :N. A
#             window on the user's own :0 is never used.
#   Vulkan    --icd file | $VK_ICD_FILENAMES | Mesa's lavapipe if a provisioned
#             copy exists (a virtual X server has no DRI3, so the hardware driver
#             cannot present into it) | the system default.
#   user dir  a private XDG_DATA_HOME under work/ref-<name>/xdg, seeded from the
#             user's own shadPS4 config so the run has a known-good config while
#             the user's ~/.local/share/shadPS4 is never written to.
#
# The emulator build carries one recorded local adaptation (see the patch and
# docs/TOOLING.md): buffer arenas are 1 GiB instead of 4 GiB, because a 4 GiB
# vkCreateBuffer exceeds what software Vulkan will allocate here and made the
# renderer assert with VK_ERROR_OUT_OF_DEVICE_MEMORY before it drew anything.
#
# No emulator is downloaded and no frame is ever fabricated: if the binary or a
# display cannot be obtained the probe says so and exits 2.
#
# Usage:
#   scripts/reference_probe.sh --build --seconds 90        # build once, then run
#   scripts/reference_probe.sh --seconds 90                # use an existing build
#   scripts/headless_probe.sh --seconds 20 --frames 8      # port side first
#
# Exit codes: 0 capture and comparison both produced numbers, 1 the run failed or
# produced no rendered frame, 2 usage or a missing prerequisite.
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 2

SECONDS_BUDGET=90
NAME="reference"
GAME="$ROOT/Game/CUSA00743"
SHADPS4_BIN="${SHADPS4_BIN:-}"
DISPLAY_ARG=""
ICD_ARG=""
COMPARE_DIR="out/frames/current"
MIN_COLORS=2
FPS=2
DO_BUILD=0

while [ $# -gt 0 ]; do
    case "$1" in
        --seconds) SECONDS_BUDGET="$2"; shift 2 ;;
        --name) NAME="$2"; shift 2 ;;
        --game) GAME="$2"; shift 2 ;;
        --shadps4) SHADPS4_BIN="$2"; shift 2 ;;
        --display) DISPLAY_ARG="$2"; shift 2 ;;
        --icd) ICD_ARG="$2"; shift 2 ;;
        --compare) COMPARE_DIR="$2"; shift 2 ;;
        --min-colors) MIN_COLORS="$2"; shift 2 ;;
        --fps) FPS="$2"; shift 2 ;;
        --build) DO_BUILD=1; shift ;;
        -h|--help) sed -n '2,48p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
done
for n in "$SECONDS_BUDGET" "$MIN_COLORS" "$FPS"; do
    case "$n" in ''|*[!0-9]*) echo "numeric option expected, got '$n'" >&2; exit 2 ;; esac
done

CHECKOUT="$ROOT/third_party/refs/shadPS4"
BUILD_DIR="$ROOT/work/shadps4-build"
PATCH="$ROOT/tools/shadps4-softvk.patch"

# --- the emulator binary ------------------------------------------------------
if [ -z "$SHADPS4_BIN" ]; then
    for candidate in \
        "$BUILD_DIR/shadps4" \
        "$BUILD_DIR/shadPS4" \
        "$BUILD_DIR/src/shadps4" \
        "$ROOT"/third_party/refs/shadPS4/build*/shadps4
    do
        [ -x "$candidate" ] && SHADPS4_BIN="$candidate" && break
    done
fi
if [ -z "$SHADPS4_BIN" ] && command -v shadps4 >/dev/null 2>&1; then
    SHADPS4_BIN="$(command -v shadps4)"
fi

if { [ -z "$SHADPS4_BIN" ] || [ ! -x "$SHADPS4_BIN" ]; } && [ "$DO_BUILD" -eq 1 ]; then
    if [ ! -f "$CHECKOUT/CMakeLists.txt" ]; then
        echo "reference probe: no shadPS4 checkout at $CHECKOUT to build" >&2
        exit 2
    fi
    echo "reference probe: building shadPS4 into $BUILD_DIR (this is the long step)"
    # The checkout's externals are submodules; an empty one makes CMake fail with a
    # missing add_subdirectory, so fetch them (source, not an emulator binary).
    git -C "$CHECKOUT" submodule update --init --recursive --depth 1 >/dev/null 2>&1
    # Recorded local adaptation for software Vulkan (see docs/TOOLING.md).
    if [ -f "$PATCH" ] && ! git -C "$CHECKOUT" apply --reverse --check "$PATCH" 2>/dev/null; then
        git -C "$CHECKOUT" apply "$PATCH" || echo "reference probe: could not apply $PATCH" >&2
    fi
    cmake -S "$CHECKOUT" -B "$BUILD_DIR" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_COMPILER="${CC:-clang}" -DCMAKE_CXX_COMPILER="${CXX:-clang++}" \
        -DENABLE_SYSTEM_LIBRARIES=OFF > "$ROOT/work/shadps4-configure.log" 2>&1
    if [ $? -ne 0 ]; then
        echo "reference probe: cmake configure failed, see work/shadps4-configure.log" >&2
        tail -15 "$ROOT/work/shadps4-configure.log" >&2
        exit 1
    fi
    cmake --build "$BUILD_DIR" --target shadps4 -j "${JOBS:-2}" > "$ROOT/work/shadps4-build.log" 2>&1
    if [ $? -ne 0 ]; then
        echo "reference probe: the shadPS4 build failed, see work/shadps4-build.log" >&2
        tail -20 "$ROOT/work/shadps4-build.log" >&2
        exit 1
    fi
    SHADPS4_BIN="$BUILD_DIR/shadps4"
fi

if [ -z "$SHADPS4_BIN" ] || [ ! -x "$SHADPS4_BIN" ]; then
    echo "reference probe: no shadPS4 binary" >&2
    echo "  tried: --shadps4, \$SHADPS4_BIN, $BUILD_DIR/shadps4," >&2
    echo "         third_party/refs/shadPS4/build*/shadps4, and shadps4 on PATH" >&2
    echo "  run with --build to compile this project's checkout" >&2
    exit 2
fi
if [ ! -d "$GAME" ]; then
    echo "reference probe: no game directory at $GAME (bring your own dump)" >&2
    exit 2
fi

# --- the display -------------------------------------------------------------
OUT="work/ref-${NAME}"
# The capture the port is graded against lives in out/frames/reference, beside the
# port's own frames in out/frames/current. Old captures are in out/frames/oldframes.
FRAMES="$ROOT/out/frames/reference"
XDG="$PWD/$OUT/xdg"
RUNDIR="$PWD/$OUT/run"
mkdir -p "$FRAMES" "$XDG/shadPS4" "$RUNDIR"
rm -f "$FRAMES"/frame-*.png

XVFB_PID=""
FFMPEG_PID=""
DISP=""
cleanup() {
    [ -n "${FFMPEG_PID:-}" ] && kill "$FFMPEG_PID" 2>/dev/null
    [ -n "${XVFB_PID:-}" ] && kill "$XVFB_PID" 2>/dev/null && wait "$XVFB_PID" 2>/dev/null
}
trap cleanup EXIT INT TERM

if [ -n "$DISPLAY_ARG" ]; then
    DISP="${DISPLAY_ARG#:}"
    echo "reference probe: using the display you named, :$DISP"
else
    XVFB_BIN=""
    if command -v Xvfb >/dev/null 2>&1; then
        XVFB_BIN="$(command -v Xvfb)"
    else
        # A previous reference run may have provisioned an Xvfb under
        # build-native/refemu; reusing a binary that is on disk downloads nothing.
        for candidate in "$HOME"/Documents/*/build-native/refemu/xvfb/usr/bin/Xvfb; do
            [ -x "$candidate" ] && XVFB_BIN="$candidate" && break
        done
    fi
    if [ -z "$XVFB_BIN" ]; then
        echo "reference probe: no Xvfb binary (on PATH or in a reference cache)" >&2
        echo "  pass --display :N only if you want a window on that display" >&2
        exit 2
    fi
    for n in $(seq 99 130); do
        [ -e "/tmp/.X11-unix/X$n" ] || { DISP="$n"; break; }
    done
    [ -n "$DISP" ] || { echo "reference probe: no free X display in 99-130" >&2; exit 2; }
    "$XVFB_BIN" ":$DISP" -screen 0 1280x720x24 -nolisten tcp -ac -noreset \
        > "$OUT/xvfb.log" 2>&1 &
    XVFB_PID=$!
    for _ in $(seq 1 40); do
        [ -e "/tmp/.X11-unix/X$DISP" ] && break
        sleep 0.25
    done
    if [ ! -e "/tmp/.X11-unix/X$DISP" ]; then
        echo "reference probe: Xvfb did not come up on :$DISP" >&2
        cat "$OUT/xvfb.log" >&2
        exit 1
    fi
    echo "reference probe: private Xvfb on :$DISP ($XVFB_BIN)"
fi

# --- Vulkan ------------------------------------------------------------------
ICD=""
if [ -n "$ICD_ARG" ]; then
    ICD="$ICD_ARG"
elif [ -n "${VK_ICD_FILENAMES:-}" ]; then
    ICD="$VK_ICD_FILENAMES"
else
    for candidate in \
        "$HOME"/Documents/*/build-native/refemu/lvp_icd_abs.json \
        /usr/share/vulkan/icd.d/lvp_icd*.json
    do
        [ -f "$candidate" ] && ICD="$candidate" && break
    done
fi
if [ -n "$ICD" ] && [ ! -f "$ICD" ]; then
    echo "reference probe: the ICD you named does not exist: $ICD" >&2
    exit 2
fi

# --- private, known-good config ---------------------------------------------
# A brand new shadPS4 config logs asynchronously and its first run looks hung; the
# user's own config is a known-good starting point, so seed the private copy from
# it and then force the settings a headless 1280x720 window needs.
if [ -f "$HOME/.local/share/shadPS4/config.json" ]; then
    cp -r "$HOME/.local/share/shadPS4/." "$XDG/shadPS4/" 2>/dev/null
fi
python3 - "$XDG/shadPS4/config.json" <<'PY'
import json, os, sys
path = sys.argv[1]
try:
    with open(path) as f:
        cfg = json.load(f)
except Exception:
    cfg = {}
gpu = cfg.setdefault("GPU", {})
gpu.update({
    "full_screen": False,
    "full_screen_mode": "Windowed",
    "window_width": 1280,
    "window_height": 720,
    "internal_screen_width": 1280,
    "internal_screen_height": 720,
})
with open(path, "w") as f:
    json.dump(cfg, f, indent=2)
PY

# --- capture and run ---------------------------------------------------------
if command -v ffmpeg >/dev/null 2>&1; then
    ffmpeg -loglevel error -f x11grab -framerate "$FPS" -video_size 1280x720 \
        -i ":$DISP" -t "$SECONDS_BUDGET" -y "$FRAMES/frame-%04d.png" \
        > "$OUT/ffmpeg.log" 2>&1 &
    FFMPEG_PID=$!
else
    echo "reference probe: ffmpeg is missing, so no frames can be captured" >&2
fi

echo "reference probe: name=$NAME budget=${SECONDS_BUDGET}s display=:$DISP fps=$FPS"
echo "  emulator: $SHADPS4_BIN"
echo "  game:     $GAME"
echo "  data dir: $OUT/xdg (private copy; your own shadPS4 data is untouched)"
[ -n "$ICD" ] && echo "  Vulkan:   VK_ICD_FILENAMES=$ICD"

START=$(date +%s)
(
    cd "$RUNDIR" || exit 1
    env DISPLAY=":$DISP" SDL_VIDEODRIVER=x11 XDG_DATA_HOME="$XDG" \
        ${ICD:+VK_ICD_FILENAMES="$ICD" VK_DRIVER_FILES="$ICD"} \
        timeout -k 5 "$SECONDS_BUDGET" "$SHADPS4_BIN" --game "$GAME"
) > "$OUT/shadps4.log" 2>&1
RC=$?
WALL=$(( $(date +%s) - START ))
if [ -n "$FFMPEG_PID" ]; then
    kill "$FFMPEG_PID" 2>/dev/null
    wait "$FFMPEG_PID" 2>/dev/null
    FFMPEG_PID=""
fi

CRASH=$(grep -cE "Assertion Failed|Invalid memory access|Unhandled exception" "$OUT/shadps4.log" 2>/dev/null || true)
: "${CRASH:=0}"
NFRAMES=$(ls -1 "$FRAMES"/frame-*.png 2>/dev/null | wc -l)

echo "  log:     $OUT/shadps4.log"
echo "  frames:  $FRAMES ($NFRAMES captured)"
echo "  rc=$RC wall=${WALL}s crash_lines=$CRASH"

FAIL=0
note() { echo "  FAIL: $*" >&2; FAIL=1; }
[ "$NFRAMES" -gt 0 ] || note "no frames were captured from :$DISP"

if [ "$NFRAMES" -gt 0 ]; then
    echo ""
    echo "== reference frames (shared colour measure)"
    python3 tools/frame_compare.py "$FRAMES" || note "the reference frames could not be measured"
    BEST=$(python3 tools/frame_compare.py "$FRAMES" --json 2>/dev/null |
           python3 -c "import json,sys; d=json.load(sys.stdin); print(d['summary']['best_colours'])" 2>/dev/null)
    : "${BEST:=0}"
    [ "$BEST" -ge "$MIN_COLORS" ] || note "the reference presented only cleared frames (best_colours=$BEST < $MIN_COLORS)"

    if ls "$ROOT/$COMPARE_DIR"/frame-*.png >/dev/null 2>&1; then
        echo ""
        echo "== port vs reference (same measure, tools/frame_compare.py)"
        python3 tools/frame_compare.py "$ROOT/$COMPARE_DIR" --against "$FRAMES"
    else
        echo ""
        echo "  note: no port frames under $COMPARE_DIR; run"
        echo "        scripts/headless_probe.sh --seconds 20 --frames 8  first"
    fi
fi

if [ "$FAIL" -ne 0 ]; then
    echo "reference probe: FAILED" >&2
    exit 1
fi
echo "reference probe: OK"

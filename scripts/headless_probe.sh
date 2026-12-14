#!/usr/bin/env bash
# Headless boot probe for Symphony (Peggle 2 Ps4 Recomp).
#
# Runs the guest with no window for a fixed budget and grades the run against
# the expectations every healthy run has printed since docs/BOOTLOG.md (la)/(lb),
# so a pass can check for regressions in tens of seconds instead of reading a
# 20-second log by hand.
#
# What it does NOT change: the guest executes exactly as in a normal run. The
# only additions are the log destination and the optional audio backend, which
# the runtime already gates behind its own environment variables.
#
# Usage:
#   scripts/headless_probe.sh [--seconds N] [--name label] [--dump DIR]
#                             [--min-flips F] [--min-draws D] [--audio]
#                             [--keep-frames] [--allow-faults] [--env K=V ...]
#
# The budget must be at least 10 seconds: the guest presents nothing before that,
# so a shorter run cannot be graded (it is refused as a usage error, not failed).
#
#   --audio        enable the ALSA device sink (P2_AUDIO_DEVICE=alsa) and require
#                  it to open, accept frames and drain cleanly.
#   --frames N     dump up to N presented frames to out/frames/current (P2_FRAME_DUMP),
#                  which is what reference_probe.sh compares the emulator against.
#   --env K=V      add any runtime environment variable (repeatable), so a probe
#                  can exercise a flag without a second script.
#
# Exit codes: 0 healthy, 1 regression (details on stderr), 2 usage.
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 2

SECONDS_BUDGET=20
NAME="headless"
DUMP="Game/CUSA00743"
# The measured band on this composed frame path is 44.6-52.9 flips/s ((jr) 44.7, (js) 44.6,
# (kc) 45.6, (ke) 45.6/49.5, (jq) 52.9). The old default of 50 sat inside that band, so it
# reported REGRESSION on runs that were normal for this port. 44 is the bottom of the band:
# below it is a real regression, inside it is the known cost of composing a frame.
MIN_FLIPS=44
MIN_DRAWS=1000
AUDIO=0
ALLOW_FAULTS=0
KEEP_FRAMES=0
DUMP_FRAMES=0
EXTRA_ENV=()

while [ $# -gt 0 ]; do
    case "$1" in
        --seconds) SECONDS_BUDGET="$2"; shift 2 ;;
        --name) NAME="$2"; shift 2 ;;
        --dump) DUMP="$2"; shift 2 ;;
        --min-flips) MIN_FLIPS="$2"; shift 2 ;;
        --min-draws) MIN_DRAWS="$2"; shift 2 ;;
        --audio) AUDIO=1; shift ;;
        --allow-faults) ALLOW_FAULTS=1; shift ;;
        --keep-frames) KEEP_FRAMES=1; shift ;;
        --frames) DUMP_FRAMES="$2"; shift 2 ;;
        --allow-empty-frames) ALLOW_EMPTY=1; shift ;;
        --env) EXTRA_ENV+=("$2"); shift 2 ;;
        -h|--help) sed -n '2,32p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
done
for n in "$SECONDS_BUDGET" "$MIN_FLIPS" "$MIN_DRAWS"; do
    case "$n" in ''|*[!0-9]*) echo "numeric option expected, got '$n'" >&2; exit 2 ;; esac
done
# Measured: an 8-second run reports 0 flips and 0 draws because the guest has not
# reached its present span yet, so a probe that short would call a healthy run a
# regression. Refuse the budget instead of grading noise (2026-12-08 (lc)).
if [ "$SECONDS_BUDGET" -lt 10 ]; then
    echo "--seconds $SECONDS_BUDGET is too short: the guest presents nothing before ~10 s" >&2
    echo "  use 20 for the recorded band, 12 for a quick check" >&2
    exit 2
fi

BOOT="$ROOT/build/src/p2boot"
if [ ! -x "$BOOT" ]; then
    echo "headless probe: $BOOT is missing - build first (cmake --build build)" >&2
    exit 2
fi
if [ ! -d "$ROOT/$DUMP" ]; then
    echo "headless probe: no dump at $ROOT/$DUMP (bring your own game data)" >&2
    exit 2
fi

LOG_DIR="$ROOT/work/logs"
mkdir -p "$LOG_DIR"
LOG="$LOG_DIR/${NAME}.log"

# A probe starts from a clean frame directory so a stale frame from an earlier
# run can never be graded as this run's output.
# The frames of the pass before this one are kept: a new run moves them to
# out/frames/oldframes/<run name>-<time>/ first, so a fresh run can never be graded
# against a stale picture and no capture is lost. --keep-frames keeps them in place.
if [ "$KEEP_FRAMES" -eq 0 ] && [ -n "$(ls -A "$ROOT/out/frames/current" 2>/dev/null)" ]; then
    STASH="$ROOT/out/frames/oldframes/${NAME}-$(date +%Y%m%d-%H%M%S)"
    mkdir -p "$STASH"
    mv "$ROOT/out/frames/current"/* "$STASH"/ 2>/dev/null
fi
mkdir -p "$ROOT/out/frames/current"

START=$(date +%s)
ENV_ARGS=()
for kv in "${EXTRA_ENV[@]+"${EXTRA_ENV[@]}"}"; do
    ENV_ARGS+=("$kv")
done
if [ "$AUDIO" -eq 1 ]; then
    ENV_ARGS+=("P2_AUDIO_DEVICE=alsa")
fi
# P2_FRAME_DUMP=<cap> makes the present path write the frames it composed, which
# is what scripts/reference_probe.sh grades the emulator's frames against.
if [ "$DUMP_FRAMES" -gt 0 ]; then
    ENV_ARGS+=("P2_FRAME_DUMP=$DUMP_FRAMES")
    # A flip is only dumped once the graphics stage has composed a frame, so the dump now
    # waits for one and writes the page the presenter sampled (the same order the
    # `P2_FLIP_EVERY` path uses). `--allow-empty-frames` restores the old behaviour that
    # dumps the buffer as the guest left it, which is how a capture once graded a cleared
    # surface; it is no longer the default.
    if [ "${ALLOW_EMPTY:-0}" = "1" ]; then
        ENV_ARGS+=("P2_FRAME_DUMP_ALL=1")
    fi
fi

env "${ENV_ARGS[@]+"${ENV_ARGS[@]}"}" "$BOOT" "$DUMP" --timeout "$SECONDS_BUDGET" \
    > "$LOG" 2>&1
RC=$?
WALL=$(( $(date +%s) - START ))

last_metric() { grep -oE "$1" "$LOG" 2>/dev/null | tail -1; }

FLIPS=$(last_metric "flips: [0-9.]+/s" | grep -oE "[0-9.]+")
DRAWS=$(last_metric "\([0-9]+ packet\(s\), [0-9]+ draw\(s\)\)" | grep -oE "[0-9]+ draw" | grep -oE "[0-9]+")
BUFFERS=$(last_metric "[0-9]+ command buffer\(s\)" | grep -oE "^[0-9]+")
PACKETS=$(last_metric "\([0-9]+ packet\(s\)" | grep -oE "[0-9]+")
UNRES=$(last_metric "[0-9]+ not resolvable" | grep -oE "^[0-9]+")
EXPORTS=$(last_metric "HLE: [0-9]+ export" | grep -oE "[0-9]+")
FRAMES=$(ls -1 "$ROOT/out/frames/current"/frame-*.png 2>/dev/null | wc -l)
: "${FLIPS:=0}"; : "${DRAWS:=0}"; : "${BUFFERS:=0}"; : "${PACKETS:=0}"; : "${UNRES:=0}"
: "${EXPORTS:=0}"

echo "headless probe: name=$NAME budget=${SECONDS_BUDGET}s wall=${WALL}s rc=$RC"
echo "  log: $LOG"
echo "  flips=${FLIPS}/s buffers=$BUFFERS packets=$PACKETS draws=$DRAWS unresolvable=$UNRES exports=$EXPORTS frames=$FRAMES"

FAIL=0
note() { echo "  FAIL: $*" >&2; FAIL=1; }

# The harness ends a healthy run at its own timeout with status 0. Anything else
# (a signal, a guest exit, a fault path) is a regression unless tolerated.
if [ "$RC" -ne 0 ]; then
    if [ "$ALLOW_FAULTS" -eq 1 ]; then
        echo "  rc=$RC tolerated by --allow-faults"
    else
        note "rc=$RC (a healthy run ends at its timeout with 0)"
    fi
fi

FAULTS=$(grep -cE "SIGSEGV|SIGILL|SIGBUS|the guest exited with status|unrecoverably" "$LOG" 2>/dev/null || true)
: "${FAULTS:=0}"
if [ "$FAULTS" -gt 0 ] && [ "$ALLOW_FAULTS" -eq 0 ]; then
    note "$FAULTS fault/exit line(s) in the log: $(grep -m1 -E 'SIGSEGV|SIGILL|SIGBUS|the guest exited with status|unrecoverably' "$LOG")"
fi

# awk, not bash arithmetic: the metric is a decimal.
if awk -v got="$FLIPS" -v want="$MIN_FLIPS" 'BEGIN { exit !(got + 0 >= want + 0) }'; then
    :
else
    note "flips=${FLIPS}/s < --min-flips $MIN_FLIPS (the 56.8-59.4 band was recorded when nothing" \
         "composed - the frame was one black colour on all 2,073,600 pixels, docs/BOOTLOG.md (kc):336 -" \
         "so it can only be met by a run that paints no frame; a composed flip costs ~33 ms)"
fi
if [ "$DRAWS" -lt "$MIN_DRAWS" ]; then
    note "draws=$DRAWS < --min-draws $MIN_DRAWS (the frame path may have stopped early)"
fi
if [ "$EXPORTS" -lt 250 ]; then
    note "HLE export census missing or shrunken (exports=$EXPORTS, was 297)"
fi
if [ "$FRAMES" -eq 0 ]; then
    if [ "$DUMP_FRAMES" -gt 0 ]; then
        note "--frames $DUMP_FRAMES was requested but no frame reached out/frames/current"
    else
        echo "  note: no frames were written (pass --frames N to dump presented frames)"
    fi
fi

if [ "$AUDIO" -eq 1 ]; then
    OPENED=$(grep -c "audio] device: alsa .* opened" "$LOG" 2>/dev/null || true)
    if [ "${OPENED:-0}" -eq 0 ]; then
        note "audio was requested but no ALSA device line is in the log: $(grep -m1 'audio] device' "$LOG" || echo 'no audio] device line')"
    else
        FAILED_WRITES=$(grep -oE "[0-9]+ failed write\(s\)" "$LOG" | tail -1 | grep -oE "^[0-9]+")
        : "${FAILED_WRITES:=0}"
        DEV_FRAMES=$(grep -oE "[0-9]+ frame\(s\) written" "$LOG" | tail -1 | grep -oE "^[0-9]+")
        : "${DEV_FRAMES:=0}"
        if [ "$FAILED_WRITES" -ne 0 ]; then
            note "$FAILED_WRITES failed device write(s)"
        fi
        if [ "$DEV_FRAMES" -eq 0 ]; then
            note "the audio device accepted no frames"
        fi
        grep -q "drain ok" "$LOG" || note "the audio device did not drain cleanly"
        echo "  audio: device frames=$DEV_FRAMES failed_writes=$FAILED_WRITES drain=$(grep -oE 'drain [a-z]+' "$LOG" | tail -1)"
    fi
fi

if [ "$FAIL" -ne 0 ]; then
    echo "headless probe: REGRESSION" >&2
    exit 1
fi
echo "headless probe: OK"

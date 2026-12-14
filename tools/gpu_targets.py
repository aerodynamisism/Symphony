#!/usr/bin/env python3
"""Re-derives a draw's colour-target routing from the words a run recorded.

`P2_GPU_XFORM=1` writes `out/xform/targets.txt` when it sees a colour target for the
first time: the draw number, the raw `CB_COLOR0_BASE` value the guest's context carried,
whether the run judged it a presented buffer, and the addresses the guest registered for
presentation (`sceVideoOutRegisterBuffers`), plus the surface geometry.

This tool does not trust the run's verdict. It applies the unit rule to the raw value
itself - this engine stores the scanout address in 256-byte units, so `target << 8`
truncated to 32 bits is the word compared with each registered buffer - and reports
which buffer, if any, the draw writes. It also checks that a draw judged presented is
exactly one the rule can derive, and that an offscreen verdict is not a match the run
simply missed.

Usage: python3 tools/gpu_targets.py [xform dir]
Exit status: 0 when every recorded verdict matches the re-derivation, 1 otherwise.
"""

import os
import sys


def read_kv(path: str) -> dict[str, str]:
    values = {}
    with open(path) as f:
        for line in f:
            line = line.strip()
            if "=" in line:
                k, v = line.split("=", 1)
                values[k] = v
    return values


def match(target: int, buffers: list[int]) -> int:
    """The presented buffer this target names, or -1.

    Three readings are accepted, in the order the runtime tries them: the 256-byte unit
    this engine uses, the value as given, and its low 32 bits."""
    for i, b in enumerate(buffers):
        if (target << 8) & 0xFFFFFFFF == b & 0xFFFFFFFF:
            return i
    for i, b in enumerate(buffers):
        if target == b or (target & 0xFFFFFFFF) == (b & 0xFFFFFFFF):
            return i
    return -1


def main(argv: list[str]) -> int:
    dir_path = argv[1] if len(argv) > 1 else "work/xform"
    path = os.path.join(dir_path, "targets.txt")
    if not os.path.exists(path):
        print(f"{path} missing: a run with P2_GPU_XFORM=1 writes it at the first draw",
              file=sys.stderr)
        return 1
    rec = read_kv(path)
    try:
        target = int(rec["target"], 16)
        buffers = [int(rec[f"buffer{i}"], 16) for i in range(2)]
        recorded = int(rec["scanout"])
        recorded_buffer = int(rec["buffer"])
        width = int(rec["width"])
        height = int(rec["height"])
        pitch = int(rec["pitch"])
    except (KeyError, ValueError) as exc:
        print(f"{path}: {exc}", file=sys.stderr)
        return 1

    derived = match(target, buffers)
    print(f"== {dir_path}: draw {rec.get('draw')}, CB_COLOR0_BASE 0x{target:x}")
    print(f"   surface {width}x{height} pitch {pitch}")
    for i, b in enumerate(buffers):
        print(f"   registered buffer {i}: 0x{b:x} (word 0x{b & 0xFFFFFFFF:08x}); "
              f"target << 8 -> word 0x{(target << 8) & 0xFFFFFFFF:08x}"
              + ("  <- match" if derived == i else ""))
    if derived < 0:
        print("   re-derived: an offscreen allocation, not a presented surface")
    else:
        print(f"   re-derived: the presented surface of buffer {derived}")
    print(f"   recorded by the run: scanout={recorded} buffer={recorded_buffer}")
    ok = (derived >= 0) == bool(recorded) and (derived == recorded_buffer or derived < 0)
    print("   verdict:", "agrees with the re-derivation" if ok else "DISAGREES")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))

#!/usr/bin/env python3
"""Summarise a Symphony run log for debugging, without re-running the guest.

Reads the log a `p2boot` run wrote (or a shadPS4 log, which is recognised by its
own lines) and reports the things a debugging session starts from: the stop and
its address, the HLE census, the imports that were served and the ones answered
with 0, the audio/pad device lines, the GPU counters, and the first fault.

This is a reader only: it opens the log, prints a report and touches nothing.

Usage:
    python3 tools/emu_debug.py work/logs/headless.log
    python3 tools/emu_debug.py work/logs/x.log --imports 15 --json
    python3 tools/emu_debug.py --compare work/logs/a.log work/logs/b.log
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from collections import Counter
from pathlib import Path

METRICS = {
    "flips_per_s": re.compile(r"flips:\s*([0-9.]+)/s"),
    "command_buffers": re.compile(r"gnm:\s*(\d+) command buffer"),
    "packets": re.compile(r"\(\s*(\d+) packet"),
    "draws": re.compile(r",\s*(\d+) draw"),
    "unresolvable": re.compile(r"(\d+) not resolvable"),
    "hle_exports": re.compile(r"HLE:\s*(\d+) export"),
    "hle_calls": re.compile(r";\s*(\d+) call\(s\) served"),
    "answered_zero": re.compile(r"(\d+) answered 0"),
}

# `[import] libScePad scePadOpen(0x..., ...) -> 0x0 from guest 0x...`
IMPORT_RE = re.compile(r"\[import\]\s+(\S+)\s+(\S+?)\(.*?\)\s*->\s*(0x[0-9a-fA-F]+|\d+)")
HLE_LINE_RE = re.compile(r"^\[hle\]\s*(.*)$")
FAULT_RE = re.compile(r"SIGSEGV|SIGILL|SIGBUS|the guest exited with status|unrecoverably")


def parse(path: Path) -> dict:
    metrics: dict[str, float] = {}
    imports: Counter[str] = Counter()
    zero_answers: Counter[str] = Counter()
    hle: Counter[str] = Counter()
    faults: list[str] = []
    stop = ""
    lines = 0
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        lines += 1
        for key, rx in METRICS.items():
            m = rx.search(line)
            if m:
                metrics[key] = float(m.group(1)) if "." in m.group(1) else int(m.group(1))
        m = IMPORT_RE.search(line)
        if m:
            lib, name, ret = m.group(1), m.group(2), m.group(3)
            imports[f"{lib}.{name}"] += 1
            if int(ret, 0) == 0:
                zero_answers[f"{lib}.{name}"] += 1
        m = HLE_LINE_RE.search(line)
        if m:
            hle[m.group(1).split("(")[0].strip()] += 1
        if FAULT_RE.search(line) and len(faults) < 5:
            faults.append(line.strip())
        if not stop and re.search(r"the guest (faulted|exited)", line):
            stop = line.strip()
    return {
        "log": str(path),
        "lines": lines,
        "metrics": metrics,
        "imports": dict(imports),
        "answered_zero": dict(zero_answers),
        "hle_lines": dict(hle),
        "faults": faults,
        "stop": stop,
    }


def report(data: dict, top: int) -> None:
    print(f"log: {data['log']} ({data['lines']} line(s))")
    m = data["metrics"]
    if m:
        ordered = ("flips_per_s", "command_buffers", "packets", "draws", "unresolvable",
                   "hle_exports", "hle_calls", "answered_zero")
        print("metrics: " + "  ".join(f"{k}={m[k]}" for k in ordered if k in m))
    else:
        print("metrics: none parsed (was this a p2boot run?)")
    if data["stop"]:
        print(f"stop: {data['stop']}")
    for line in data["faults"]:
        print(f"fault: {line}")
    if data["imports"]:
        total = sum(data["imports"].values())
        print(f"import calls traced: {total} across {len(data['imports'])} export(s)")
        for name, count in sorted(data["imports"].items(), key=lambda kv: -kv[1])[:top]:
            print(f"  {count:8d}  {name}")
        if data["answered_zero"]:
            print("answered 0 (first call, the HLE returns 0 = success):")
            for name, count in sorted(data["answered_zero"].items(), key=lambda kv: -kv[1])[:top]:
                print(f"  {count:8d}  {name}")
    else:
        print("import calls traced: none (run with P2_TRACE_IMPORT=<lib> to collect them)")
    if data["hle_lines"]:
        print("hle log lines:")
        for name, count in sorted(data["hle_lines"].items(), key=lambda kv: -kv[1])[:top]:
            print(f"  {count:8d}  {name}")


def ratios(m: dict) -> dict:
    """Per-buffer invariants, so runs of different lengths stay comparable.

    Two runs with different budgets have very different totals, but the frame path
    should spend the same work per command buffer. `flips_per_s` is already a rate.
    """
    buffers = m.get("command_buffers") or 0
    out = {}
    for key in ("draws", "packets", "hle_calls", "answered_zero"):
        if buffers and key in m:
            out[f"{key}_per_buffer"] = m[key] / buffers
    if "flips_per_s" in m:
        out["flips_per_s"] = m["flips_per_s"]
    return out


def compare(a: dict, b: dict) -> int:
    ka, kb = a["metrics"], b["metrics"]
    keys = sorted(set(ka) | set(kb))
    print(f"{'metric':<22} {'A':>14} {'B':>14} {'delta':>22}")
    drift = 0
    for key in keys:
        va, vb = ka.get(key), kb.get(key)
        if va is None or vb is None:
            print(f"{key:<22} {str(va):>14} {str(vb):>14} {'(missing)':>22}")
            drift += 1
            continue
        delta = vb - va
        pct = (delta / va * 100.0) if va else 0.0
        print(f"{key:<22} {va:>14} {vb:>14} {delta:>+16.3f} ({pct:+.1f}%)")

    ra, rb = ratios(ka), ratios(kb)
    print("")
    print(f"{'per command buffer':<22} {'A':>14} {'B':>14} {'delta':>22}")
    for key in sorted(set(ra) | set(rb)):
        va, vb = ra.get(key), rb.get(key)
        if va is None or vb is None:
            print(f"{key:<22} {str(va):>14} {str(vb):>14} {'(missing)':>22}")
            drift += 1
            continue
        delta = vb - va
        pct = (delta / va * 100.0) if va else 0.0
        print(f"{key:<22} {va:>14.4f} {vb:>14.4f} {delta:>+16.4f} ({pct:+.1f}%)")
        if abs(pct) > 10.0:
            drift += 1

    if a["stop"] != b["stop"]:
        print(f"stop A: {a['stop'] or '-'}")
        print(f"stop B: {b['stop'] or '-'}")
        drift += 1
    if a["faults"] != b["faults"]:
        print("faults differ:")
        for line in a["faults"]:
            if line not in b["faults"]:
                print(f"  only A: {line}")
        for line in b["faults"]:
            if line not in a["faults"]:
                print(f"  only B: {line}")
        drift += 1
    only_a = set(a["imports"]) - set(b["imports"])
    only_b = set(b["imports"]) - set(a["imports"])
    if only_a or only_b:
        print(f"imports only in A: {sorted(only_a) or '-'}")
        print(f"imports only in B: {sorted(only_b) or '-'}")
        drift += 1
    print(f"\n{drift} difference(s) outside 10% on a rate/invariant, or structurally different")
    return 1 if drift else 0


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("log", nargs="?", help="run log to summarise")
    ap.add_argument("--compare", nargs=2, metavar=("A", "B"), help="compare two run logs")
    ap.add_argument("--imports", type=int, default=10, help="top imports to print (default 10)")
    ap.add_argument("--json", action="store_true", help="print the parsed data as JSON")
    args = ap.parse_args(argv)

    if args.compare:
        a, b = Path(args.compare[0]), Path(args.compare[1])
        for p in (a, b):
            if not p.is_file():
                print(f"no such log: {p}", file=sys.stderr)
                return 2
        return compare(parse(a), parse(b))
    if not args.log:
        ap.print_help()
        return 2
    path = Path(args.log)
    if not path.is_file():
        print(f"no such log: {path}", file=sys.stderr)
        return 2
    data = parse(path)
    if args.json:
        json.dump(data, sys.stdout, indent=2)
        print()
    else:
        report(data, args.imports)
    return 0 if not data["faults"] else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

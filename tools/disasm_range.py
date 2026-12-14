#!/usr/bin/env python3
"""Print a guest address range from the generated disassembly text.

Reading a stall out of the guest's own code means jumping to an address a trace printed
(`0x40300e80`, `0x40624b40`) and reading the instructions around it. `objdump` on the 12 MB image
takes a few seconds per range; `scripts/prepare.py` already writes `work/disasm/load0.txt` once, so
this tool just cuts a window out of it.

    python3 tools/disasm_range.py 0x40300e80 0x140      # start and length
    python3 tools/disasm_range.py 0x40300e80 0x40301200 # start and end
    python3 tools/disasm_range.py 0x40300e80 0x140 -g 0x19   # only lines matching a regex, with context

Read-only: it prints and exits, nothing in `out/` is touched. Standard library only.
"""
import argparse
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TEXT = ROOT / "work" / "disasm" / "load0.txt"
IMAGE = ROOT / "work" / "disasm" / "load0.bin"
BASE = 0x40000000
LINE = re.compile(r"^\s*([0-9a-f]+):\t(\S+)\s*(.*)$")


def ensure_text() -> None:
    """Generate work/disasm/load0.txt from work/disasm/load0.bin when it is missing."""
    if TEXT.exists():
        return
    if not IMAGE.exists():
        sys.exit(f"{IMAGE} is missing: run python3 scripts/prepare.py CUSA00743 first")
    TEXT.parent.mkdir(parents=True, exist_ok=True)
    with TEXT.open("w") as out:
        subprocess.run(
            ["objdump", "-D", "-b", "binary", "-m", "i386:x86-64",
             f"--adjust-vma=0x{BASE:x}", "--no-show-raw-insn", str(IMAGE)],
            stdout=out, check=True,
        )


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("start", help="first guest address, e.g. 0x40300e80")
    ap.add_argument("extent", help="length or last address, e.g. 0x140 or 0x40301200")
    ap.add_argument("-g", "--grep", help="only print instructions whose text matches this regex")
    ap.add_argument("-c", "--context", type=int, default=3, help="lines of context with --grep")
    args = ap.parse_args()

    start = int(args.start, 0)
    extent = int(args.extent, 0)
    end = extent if extent > start else start + extent

    ensure_text()
    rows = []
    with TEXT.open(errors="replace") as fh:
        for line in fh:
            m = LINE.match(line)
            if m:
                addr = int(m.group(1), 16)
                if start <= addr < end:
                    rows.append((addr, m.group(2), m.group(3).strip()))

    if not rows:
        sys.exit(f"no instructions between 0x{start:x} and 0x{end:x} in {TEXT}")

    if args.grep:
        want = re.compile(args.grep)
        keep = set()
        for i, (_addr, mnemonic, operands) in enumerate(rows):
            if want.search(f"{mnemonic} {operands}"):
                keep.update(range(max(0, i - args.context), min(len(rows), i + args.context + 1)))
        rows = [rows[i] for i in sorted(keep)]
        if not rows:
            sys.exit(f"no instruction matching {args.grep!r} in the range")

    for addr, mnemonic, operands in rows:
        print(f"0x{addr:x}: {mnemonic} {operands}".rstrip())


if __name__ == "__main__":
    main()

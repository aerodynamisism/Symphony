#!/usr/bin/env python3
"""Print what a dumped command buffer carries *between* consecutive draw packets.

Why this exists: the port decodes a submission after the guest built it, so the port's own register
block cannot tell "the guest issued identical draws" apart from "the port dropped a per-draw update".
Only the raw bytes can. This tool walks one `P2_GPU_DUMP=1` file (`out/dcb/*.bin`) with the same PM4
length rules the decoder uses, and for every draw packet prints the packets that precede it since the
previous draw: their type, opcode, register and payload words. Two draws with the same list carry the
same launch state in the stream itself.

Usage:
  python3 tools/dcb_drawdiff.py out/dcb/00320-dcb0.bin [--draws 1-6] [--all]

Doc: docs/TOOLING.md, docs/GRAPHICS.md.
"""

import sys


def words(data):
    n = len(data) // 4
    out = [0] * n
    for i in range(n):
        out[i] = int.from_bytes(data[i * 4:i * 4 + 4], "little")
    return out


KNOWN_TYPE3 = {0x10, 0x2D, 0x2F, 0x30, 0x37, 0x40, 0x41, 0x47, 0x48, 0x58, 0x63, 0x81, 0x86}


def packets(w):
    """Yield (offset_words, kind, op, payload_words) with the decoder's length rules."""
    at, dw = 0, len(w)
    while at < dw:
        while at < dw and w[at] == 0:
            at += 1
        if at >= dw:
            return
        d0 = w[at]
        typ = d0 >> 30
        count = (d0 >> 16) & 0x3FFF
        op = (d0 >> 8) & 0xFF if typ == 3 else 0
        if typ == 3:
            n = 0 if op == 0x10 else count + 1
        elif typ == 2:
            n = count
        else:
            n = count + 1
        if typ == 1 or (typ == 0 and n > 256) or (typ == 3 and (op not in KNOWN_TYPE3 or (op == 0x10 and count))):
            at += 1
            continue
        if at + 1 + n > dw:
            at += 1
            continue
        yield at * 4, typ, op, d0, w[at + 1:at + 1 + n]
        at += 1 + n


def describe(typ, op, d0, pay):
    if typ == 3:
        name = {0x2D: "DRAW_INDEX_AUTO", 0x2F: "DRAW_INDEX_2", 0x30: "DRAW_INDEX_OFFSET_2",
                0x37: "WRITE_DATA", 0x47: "EVENT_WRITE_EOP", 0x58: "ACQUIRE_MEM",
                0x81: "WRITE_CONST_RAM", 0x10: "NOP", 0x40: "COPY_DATA", 0x41: "CP_DMA"}.get(op, "op%02x" % op)
        return "T3 %s(0x%02x) %s" % (name, op, " ".join("%08x" % v for v in pay[:8]))
    # Type 0 and type 2 register writes carry the first register index in the header's low
    # 16 bits; the payload is one word per register, ascending from there.
    reg = d0 & 0xFFFF
    return "T%d reg 0x%03x %s" % (typ, reg, " ".join("%08x" % v for v in pay[:8]))


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    path = argv[1]
    lo, hi = 1, 6
    span_before = 8
    for a in argv[2:]:
        if a.startswith("--before"):
            span_before = int(a.split("=", 1)[1])
        elif a.startswith("--draws"):
            span = a.split("=", 1)[1] if "=" in a else "1-6"
            parts = span.split("-")
            lo = int(parts[0])
            hi = int(parts[1]) if len(parts) > 1 else lo
    w = words(open(path, "rb").read())
    since = []
    draw = 0
    for off, typ, op, d0, pay in packets(w):
        is_draw = typ == 3 and op in (0x2D, 0x2F, 0x30)
        if not is_draw:
            since.append(describe(typ, op, d0, pay))
            continue
        draw += 1
        if lo <= draw <= hi:
            head = " ".join("%08x" % v for v in pay[:6])
            print("[%s] draw #%d @+0x%03x payload %s" % (path.split("/")[-1], draw, off, head))
            for line in since[-span_before:]:
                print("    before: " + line)
        since = []
    print("%s: %d draw packet(s)" % (path.split("/")[-1], draw))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

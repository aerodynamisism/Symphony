#!/usr/bin/env python3
"""Read a command-buffer dump and report, per draw, the register state the guest itself
wrote - without the runtime's decoder.

The question this answers: the C driver's counters say every draw of a run carries the
same vertex stream and the same colour dword. That could mean the guest only clears, or
it could mean the driver is serving a cached state block. So this reads the dumped DCB
bytes and replays the PM4 register writes exactly as the guest laid them out, printing
the raw values at each draw and which offsets changed since the previous draw. Nothing
here comes from the runtime's mirror.

Usage: python3 tools/gpu_perdraw.py [out/dcb] [--draws N] [--state]
"""
import glob
import os
import struct
import sys

DRAW_OPS = {0x27: "DRAW_INDEX_2", 0x2D: "DRAW_INDEX_AUTO", 0x2E: "DRAW_INDEX_MULTI_AUTO",
            0x35: "DRAW_INDEX_OFFSET_2"}
NOP = 0x10


def walk(data):
    """Yields ('write', space, offset, values) and ('draw', op, args) in stream order."""
    w = struct.unpack_from("<%dI" % (len(data) // 4), data)
    at, end = 0, len(w)
    while at < end:
        d0 = w[at]
        if d0 == 0:
            rest = at
            while rest < end and w[rest] == 0:
                rest += 1
            at = rest
            continue
        ptype = d0 >> 30
        op = (d0 >> 8) & 0xFF
        count = (d0 >> 16) & 0x3FFF
        if ptype == 3:
            n = 0 if op == NOP else count + 1
        elif ptype == 2:
            n = count
        else:
            n = count + 1
        if ptype == 1 or (ptype == 0 and n > 256) or at + 1 + n > end:
            at += 1
            continue
        payload = w[at + 1:at + 1 + n]
        if ptype == 3:
            if op in (0x69, 0x76, 0x79) and len(payload) >= 1:
                space = {0x69: "ctx", 0x76: "sh", 0x79: "uc"}[op]
                yield ("write", space, payload[0], payload[1:])
            elif op in DRAW_OPS:
                yield ("draw", op, payload)
        at += 1 + n


def main(argv):
    root = "work/dcb"
    ndraws = 20
    want_state = True
    i = 1
    while i < len(argv):
        a = argv[i]
        if a == "--draws":
            i += 1
            ndraws = int(argv[i], 0)
        elif a == "--state":
            want_state = True
        elif not a.startswith("-"):
            root = a
        i += 1

    files = sorted(glob.glob(os.path.join(root, "*-dcb*.bin")))
    if not files:
        print("no DCB dumps under %s" % root)
        return 1
    sh, ctx, uc = {}, {}, {}
    seen = {}
    print("%d command buffer(s); per-draw state as the guest wrote it" % len(files))
    printed = 0
    frame = -1
    for path in files:
        data = open(path, "rb").read()
        frame += 1
        changed = {}
        last = {"ctx": {}, "sh": {}, "uc": {}}
        draw_no = 0
        for ev in walk(data):
            if ev[0] == "write":
                _, space, reg, vals = ev
                mirror = {"ctx": ctx, "sh": sh, "uc": uc}[space]
                for k, v in enumerate(vals):
                    key = reg + k
                    mirror[key] = v
                    last[space][key] = v
                continue
            _, op, payload = ev
            count = payload[0] if payload else 0
            inst = payload[1] if len(payload) > 1 else 0
            draw_no += 1
            key = (ctx.get(0x318, 0), sh.get(0x54, 0), sh.get(0x4E, 0), sh.get(0x10, 0))
            seen[key] = seen.get(key, 0) + 1
            if printed < ndraws:
                printed += 1
                print("\n[%s] draw #%d %s count=%d inst=%d" %
                      (os.path.basename(path), draw_no, DRAW_OPS[op], count, inst))
                if want_state:
                    print("  CB      ctx[0x300..0x33f] = %s" % " ".join(
                        "%03x:%08x" % (r, ctx[r]) for r in sorted(ctx)
                        if 0x300 <= r <= 0x33F))
                    print("  SH      0x0c..0x1b = %s" % " ".join(
                        "%02x:%08x" % (r, sh.get(r, 0)) for r in range(0x0C, 0x1C)))
                    print("  SH      VS 0x48..0x49 = %08x %08x   PS 0x08..0x09 = %08x %08x" %
                          (sh.get(0x48, 0), sh.get(0x49, 0), sh.get(0x08, 0), sh.get(0x08 + 1, 0)))
                    print("  SH      0x4c..0x57 = %s" % " ".join(
                        "%02x:%08x" % (r, sh.get(r, 0)) for r in range(0x4C, 0x58)))
                    wrote = sorted(set(list(last["ctx"]) + list(last["sh"])))
                    print("  written since the previous draw: ctx %s | sh %s" % (
                        " ".join("%03x" % r for r in wrote if r in last["ctx"]) or "-",
                        " ".join("%02x" % r for r in wrote if r in last["sh"]) or "-"))
                last = {"ctx": {}, "sh": {}, "uc": {}}
    print("\ndistinct (CB_COLOR0_BASE, SH 0x54 V#, SH 0x4e attribute table, SH 0x10 T#) over %d "
          "draw(s): %d" % (sum(seen.values()), len(seen)))
    for key, n in sorted(seen.items(), key=lambda kv: -kv[1])[:10]:
        print("  CB %08x  V# %08x  attr %08x  T# %08x   x%d" % (key[0], key[1], key[2], key[3], n))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

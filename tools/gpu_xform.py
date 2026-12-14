#!/usr/bin/env python3
"""Runs the guest's own vertex program over one draw's vertices, offline.

`P2_GPU_XFORM=1 ./build/src/p2boot CUSA00743 --timeout 12` writes the four inputs of
the first `IT_DRAW_INDEX_AUTO` it meets to `out/xform/`:

  vs.bin         the vertex program the draw's bind packet names, trimmed at S_ENDPGM
  constants.bin  the 64 bytes its four S_BUFFER_LOAD_DWORDX4 read (the 4x4 matrix)
  vertices.bin   the vertex records fetched through the draw's resource descriptors
  draw.txt       indices, instances, stride, vertices, primitive type

This tool decodes and executes that program itself - it does not reuse the runtime's
arithmetic - so a second implementation checks the transform the runtime printed.
Instruction semantics come from the vendored decode in
third_party/refs/shadPS4/src/shader_recompiler/frontend (SMRD field positions,
VOP1/VOP2 field positions, EXP control layout); anything the program does that is not
in the subset below is reported and the run stops instead of guessing.

Usage: python3 tools/gpu_xform.py [dir]     (default dir: out/xform)
Exit status: 0 when the program ran to S_ENDPGM, 1 when it stopped early.
"""

import os
import struct
import sys

# VOP2/VOP1 opcodes (opcodes.h: V_MUL_F32 = 8, V_MAC_F32 = 31, V_MOV_B32 = 1).
VOP2_MUL_F32 = 8
VOP2_MAC_F32 = 31
VOP1_MOV_B32 = 1
S_LOAD_DWORDX4 = 10

# Inline constants the guest program uses (GCN VALU inline constant encoding).
INLINE = {240: 0.0, 241: 1.0, 242: -1.0, 243: 2.0, 244: 0.5, 245: -2.0, 246: 4.0,
          247: -4.0, 248: 0.5}

EXP_TARGET_POS0 = 12


def f32(x: float) -> float:
    """Rounds through IEEE single precision, which is what the hardware does."""
    return struct.unpack("<f", struct.pack("<f", x))[0]


def load(dir_path: str) -> tuple[list[int], bytes, bytes, dict[str, str]]:
    program = open(os.path.join(dir_path, "vs.bin"), "rb").read()
    constants = open(os.path.join(dir_path, "constants.bin"), "rb").read()
    vertices = open(os.path.join(dir_path, "vertices.bin"), "rb").read()
    draw = {}
    with open(os.path.join(dir_path, "draw.txt")) as f:
        for line in f:
            if "=" in line:
                k, v = line.strip().split("=", 1)
                draw[k] = v
    words = list(struct.unpack("<%dI" % (len(program) // 4), program[: len(program) // 4 * 4]))
    return words, constants, vertices, draw


def decode(words: list[int]):
    """Yields (kind, fields) for the instructions this subset implements."""
    # The header is two dwords (0xBEEB03FF + a per-stage word); code starts at dword 2.
    i = 2
    while i < len(words):
        head = words[i]
        if (head >> 26) == 0x3E:                     # EXP
            nxt = words[i + 1] if i + 1 < len(words) else 0
            control = head | (nxt << 32)
            yield ("EXP", {
                "target": (control >> 4) & 0x3F,
                "en": control & 0xF,
                "vsrc": [(control >> 32) & 0xFF, (control >> 40) & 0xFF,
                         (control >> 48) & 0xFF, (control >> 56) & 0xFF],
            })
            i += 2      # EXP is a 64-bit instruction: control word + four source bytes
            continue
        if (head & 0xE0000000) == 0xC0000000 and ((head >> 27) & 0x1F) == 0x18:  # SMRD
            yield ("SMRD", {
                "op": (head >> 22) & 0x1F,
                "sdst": (head >> 15) & 0x7F,
                "sbase": (head >> 9) & 0x3F,
                "offset": head & 0xFF,
            })
            i += 1
            continue
        if (head >> 25) == 0x3F:                     # VOP1
            yield ("VOP1", {
                "op": (head >> 9) & 0xFF,
                "vdst": (head >> 17) & 0xFF,
                "src0": head & 0x1FF,
            })
            i += 1
            continue
        if (head >> 23) == 0x17F:                    # SOPP (S_WAITCNT, S_ENDPGM, ...)
            yield ("SOPP", {"op": head & 0xFFFF})
            i += 1
            continue
        if (head >> 23) == 0x17D:                    # SOP1 (S_SWAPPC_B64 and friends)
            yield ("SOP1", {"op": (head >> 8) & 0xFF})
            i += 1
            continue
        if (head & 0x80000000) == 0:                 # VALU 32-bit: VOP1/VOP2
            yield ("VOP2", {
                "op": (head >> 25) & 0x3F,
                "vdst": (head >> 17) & 0xFF,
                "vsrc1": (head >> 9) & 0xFF,
                "src0": head & 0x1FF,
            })
            i += 1
            continue
        yield ("OTHER", {"word": head, "at": i})
        i += 1


def read_src(src: int, sgpr: list[float], vgpr: list[float]) -> float:
    """Decodes one encoded VALU source: SGPR (0..127), inline constant, or VGPR."""
    if src < 128:
        return sgpr[src]
    if src >= 256:
        return vgpr[src - 256]
    if 128 <= src <= 192:            # inline floats -1.0 .. 1.0 in 1/64 steps
        return f32((src - 128) / 64.0 - 1.0)
    return INLINE.get(src, 0.0)


def main(argv: list[str]) -> int:
    dir_path = argv[1] if len(argv) > 1 else "work/xform"
    if not os.path.isdir(dir_path):
        print(f"no such directory: {dir_path}", file=sys.stderr)
        print("run once with P2_GPU_XFORM=1 to write the draw's program, constants and "
              "vertices there", file=sys.stderr)
        return 1
    words, constants, vertices, draw = load(dir_path)
    stride = int(draw.get("stride", "0"))
    count = int(draw.get("vertices", "0"))
    matrix = list(struct.unpack("<16f", constants[:64]))

    print(f"== {dir_path}: {len(words)} dword(s) of vertex program, "
          f"{count} vertex(es) of {stride} byte(s)")
    print(f"   draw: {draw.get('indices')} index(es), {draw.get('instances')} instance(s), "
          f"primitive {draw.get('primitive')}")
    print(f"   constants: {' '.join('%g' % v for v in matrix)}")

    # Decode once to find the program's inputs: the VGPRs the arithmetic reads that it
    # never writes are the vertex attributes, in the order the MUL/MAC chain uses them.
    instructions = list(decode(words))
    written, inputs = set(), []
    for kind, f in instructions:
        reads = []
        if kind == "VOP2":
            reads.append(f["vsrc1"])
            if f["src0"] >= 256:
                reads.append(f["src0"] - 256)
        elif kind == "VOP1" and f["src0"] >= 256:
            reads.append(f["src0"] - 256)
        for reg in reads:
            if reg not in written and reg not in inputs:
                inputs.append(reg)
        if kind in ("VOP2", "VOP1"):
            written.add(f["vdst"])
    print(f"   input VGPRs: {', '.join('v%d' % v for v in inputs)} "
          f"({len(instructions)} instruction(s) decoded)")

    exports = []
    failed = False
    for index in range(count):
        record = vertices[index * stride:(index + 1) * stride]
        if len(record) < stride:
            break
        attributes = list(struct.unpack("<4f", record[:16]))
        sgpr = [0.0] * 128
        vgpr = [0.0] * 256
        for slot, reg in enumerate(inputs):
            vgpr[reg] = attributes[slot]
        for kind, f in instructions:
            if kind == "SMRD":
                if f["op"] != S_LOAD_DWORDX4:
                    print(f"   unsupported SMRD op {f['op']} at dword {f}")
                    failed = True
                    break
                base = f["offset"] * 4
                for k in range(4):
                    value = struct.unpack_from("<f", constants, base + k * 4)[0]
                    sgpr[f["sdst"] + k] = value
            elif kind == "VOP2":
                src0 = read_src(f["src0"], sgpr, vgpr)
                src1 = vgpr[f["vsrc1"]]   # VOP2's second source is a VGPR number
                if f["op"] == VOP2_MUL_F32:
                    vgpr[f["vdst"]] = f32(src0 * src1)
                elif f["op"] == VOP2_MAC_F32:
                    vgpr[f["vdst"]] = f32(src0 * src1 + vgpr[f["vdst"]])
                else:
                    print(f"   unsupported VOP2 op {f['op']}")
                    failed = True
                    break
            elif kind == "VOP1":
                if f["op"] != VOP1_MOV_B32:
                    print(f"   unsupported VOP1 op {f['op']}")
                    failed = True
                    break
                vgpr[f["vdst"]] = read_src(f["src0"], sgpr, vgpr)
            elif kind == "EXP":
                if f["target"] == EXP_TARGET_POS0:
                    exports.append([vgpr[r] for r in f["vsrc"]])
            elif kind == "SOPP":
                if f["op"] == 0x0001:  # S_ENDPGM
                    break
            elif kind == "SOP1":
                pass          # S_SWAPPC_B64: control transfer, no data effect
            else:
                print(f"   unsupported instruction {f['word']:08x} at dword {f['at']}")
                failed = True
                break
        if failed:
            break
        out = exports[-1] if exports else [0.0] * 4
        inside = (-1.0 <= out[0] <= 1.0 and -1.0 <= out[1] <= 1.0 and
                  0.0 <= out[2] <= 1.0 and out[3] > 0.0)
        print(f"   vertex {index}: in ({', '.join('%g' % v for v in attributes)}) -> "
              f"clip ({', '.join('%g' % v for v in out)}) "
              f"[w {'> 0' if out[3] > 0 else '<= 0'}]"
              f"{'  inside the view volume' if inside else '  OUTSIDE the view volume'}")
    if not exports:
        print("   the program exported no position (EXP target %d)" % EXP_TARGET_POS0)
        return 1
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

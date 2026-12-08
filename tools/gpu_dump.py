#!/usr/bin/env python3
"""Decode what `P2_GPU_DUMP=1` writes: GCN shader binaries and PM4 command buffers.

The runtime writes the files; this tool reads them back so a measurement can be
repeated without a run. Nothing here touches the game folder, nothing is written,
and no byte of the dump is checked in (out/ is ignored).

    python3 tools/gpu_dump.py out/shaders/vs-00ffff00.bin
    python3 tools/gpu_dump.py out/dcb/000-dcb[0].bin
    python3 tools/gpu_dump.py out/dcb out/shaders        # every file in both

Provenance: the instruction field positions, the encoding masks and the opcode
numbers below were transcribed from the reference decoder in
third_party/refs/shadPS4/src/shader_recompiler/frontend (GPL-2.0-or-later), not
guessed. Only the opcodes that were actually observed are named; anything else is
printed by number so an unknown instruction is visible instead of misnamed.

Doc: docs/GRAPHICS.md (phase G0 evidence), docs/ENVIRONMENT.md (P2_GPU_DUMP).
"""
from __future__ import annotations

import glob
import os
import struct
import sys
from collections import Counter

# ---- GCN shader binaries ----------------------------------------------------

SHADER_MAGIC = 0xBEEB03FF

MASK9 = 0x1FF << 23
MASK7 = 0x7F << 25
MASK6 = 0x3F << 26
MASK5 = 0x1F << 27
MASK4 = 0xF << 28
MASK2 = 0x3 << 30
MASK1 = 1 << 31

ENCODINGS = {
    0x17D << 23: "SOP1",
    0x17F << 23: "SOPP",
    0x17E << 23: "SOPC",
    0x03F << 25: "VOP1",
    0x03E << 25: "VOPC",
    0x034 << 26: "VOP3",
    0x03E << 26: "EXP",
    0x033 << 26: "VOP3P",
    0x032 << 26: "VINTRP",
    0x036 << 26: "DS",
    0x038 << 26: "MUBUF",
    0x03A << 26: "MTBUF",
    0x03C << 26: "MIMG",
    0x018 << 27: "SMRD",
    0x00B << 28: "SOPK",
    0x002 << 30: "SOP2",
}

# Encodings whose instruction is two dwords.
LENGTH64 = {"VOP3", "VOP3P", "MUBUF", "MTBUF", "MIMG", "DS", "EXP"}

SOPP = {0: "S_NOP", 1: "S_ENDPGM", 2: "S_BRANCH", 12: "S_WAITCNT", 10: "S_BARRIER"}
SOP1 = {3: "S_MOV_B32", 4: "S_MOV_B64", 5: "S_CMOV_B32", 33: "S_SWAPPC_B64", 31: "S_GETPC_B64"}
SOP2 = {0: "S_ADD_U32", 1: "S_SUB_U32", 30: "S_LSHL_B32", 32: "S_LSHR_B32", 38: "S_MUL_I32"}
VOP1 = {0: "V_NOP", 1: "V_MOV_B32", 5: "V_CVT_F32_I32", 6: "V_CVT_F32_U32", 7: "V_CVT_U32_F32",
        8: "V_CVT_I32_F32", 51: "V_SQRT_F32"}
VOP2 = {0: "V_CNDMASK_B32", 3: "V_ADD_F32", 4: "V_SUB_F32", 8: "V_MUL_F32", 21: "V_LSHR_B32",
        25: "V_LSHL_B32", 27: "V_AND_B32", 28: "V_OR_B32", 29: "V_XOR_B32", 31: "V_MAC_F32",
        32: "V_MADMK_F32", 33: "V_MADAK_F32", 47: "V_CVT_PKRTZ_F16_F32"}
SMRD = {0: "S_LOAD_DWORD", 1: "S_LOAD_DWORDX2", 2: "S_LOAD_DWORDX4", 3: "S_LOAD_DWORDX8",
        4: "S_LOAD_DWORDX16", 8: "S_BUFFER_LOAD_DWORD", 9: "S_BUFFER_LOAD_DWORDX2",
        10: "S_BUFFER_LOAD_DWORDX4", 11: "S_BUFFER_LOAD_DWORDX8", 12: "S_BUFFER_LOAD_DWORDX16"}
MIMG = {0: "IMAGE_LOAD", 8: "IMAGE_STORE", 14: "IMAGE_GET_RESINFO", 32: "IMAGE_SAMPLE",
        33: "IMAGE_SAMPLE_CL", 36: "IMAGE_SAMPLE_L", 39: "IMAGE_SAMPLE_LZ",
        96: "IMAGE_GET_LOD"}
VINTRP = {0: "V_INTERP_P1_F32", 1: "V_INTERP_P2_F32", 2: "V_INTERP_MOV_F32"}

NAMES = {"SOPP": SOPP, "SOP1": SOP1, "SOP2": SOP2, "VOP1": VOP1, "VOP2": VOP2, "SMRD": SMRD,
         "MIMG": MIMG, "VINTRP": VINTRP}


def encoding_of(token: int) -> str:
    for mask in (MASK9, MASK7, MASK6, MASK5, MASK4, MASK2):
        hit = token & mask
        if hit in ENCODINGS:
            return ENCODINGS[hit]
    if token & MASK1 == 0:
        return "VOP2"
    return "ILLEGAL"


def opcode_of(token: int, enc: str) -> int:
    # Field positions follow the reference decoder's decodeInstruction* bodies.
    if enc in ("SOP1",):
        return (token >> 8) & 0xFF
    if enc in ("SOPP", "SOPC"):
        return (token >> 16) & 0x7F
    if enc == "SOPK":
        return (token >> 23) & 0x1F
    if enc == "SOP2":
        return (token >> 23) & 0x7F
    if enc in ("VOP1",):
        return (token >> 9) & 0xFF
    if enc == "VOPC":
        return (token >> 17) & 0xFF
    if enc == "VOP2":
        return (token >> 25) & 0x3F
    if enc == "VINTRP":
        return (token >> 16) & 0x03
    if enc == "SMRD":
        return (token >> 22) & 0x1F
    if enc in ("MIMG",):
        return (token >> 18) & 0x7F
    if enc in ("VOP3", "VOP3P"):
        return ((token >> 17) & 0x1FF)
    if enc in ("EXP", "MUBUF", "MTBUF", "DS"):
        return 0
    return 0


def describe(token: int, enc: str, op: int, hi: int | None) -> str:
    # A 64-bit instruction is read as one word here: MIMG's vaddr/vdata/srsrc/ssamp and
    # EXP's target/vgpr base live in the *second* dword, so decoding them from the low
    # 32 bits alone reported s0/v0 for every instruction (fixed 2026-12-07 (dy)).
    if hi is not None:
        token64 = (token & 0xFFFFFFFF) | (hi << 32)
    else:
        token64 = token
    name = NAMES.get(enc, {}).get(op)
    label = name or f"{enc}_{op}"
    if enc == "VOP1":
        return f"{label:<24} v{(token >> 17) & 0xFF:<3} <- src {token & 0x1FF:#x}"
    if enc == "VOP2":
        return (f"{label:<24} v{(token >> 17) & 0xFF:<3} src0={token & 0x1FF:#x} "
                f"src1=v{(token >> 9) & 0xFF}")
    if enc == "VINTRP":
        return (f"{label:<24} v{(token >> 18) & 0xFF:<3} attr={(token >> 10) & 0x3F} "
                f"chan={(token >> 8) & 0x3}")
    if enc == "SMRD":
        return (f"{label:<24} s{(token >> 15) & 0x7F:<3} sbase=s{(token >> 9) & 0x3F} "
                f"offset={token & 0xFF:#x} imm={(token >> 8) & 1}")
    if enc == "SOP1":
        return f"{label:<24} s{(token >> 16) & 0x7F:<3} ssrc0={token & 0xFF:#x}"
    if enc == "SOPP":
        return label
    if enc == "EXP":
        # EXP field positions: e_mask in dword0 bits 0-3 (en), compr bit 10, done bit 11;
        # target is dword1 bits 0-5 and the VGPR base dword1 bits 8-15.
        return (f"{label:<24} vbase=v{(token64 >> 40) & 0xFF} target={(token64 >> 32) & 0x3F} "
                f"en={(token >> 0) & 0xF} compr={(token >> 10) & 1} done={(token >> 11) & 1}")
    if enc == "MIMG":
        return (f"{label:<24} vaddr=v{(token64 >> 32) & 0xFF} vdata=v{(token64 >> 40) & 0xFF} "
                f"srsrc=s{(token64 >> 48) & 0x1F} ssamp=s{(token64 >> 53) & 0x1F} "
                f"dmask={(token >> 8) & 0xF}")
    if enc in LENGTH64:
        return f"{label:<24} lo={token:08x} hi={hi:08x}"
    return f"{label:<24} raw={token:08x}"


def dump_shader(path: str, verbose: bool) -> None:
    data = open(path, "rb").read()
    words = list(struct.unpack("<%dI" % (len(data) // 4), data[: len(data) // 4 * 4]))
    print(f"== {path}: {len(data)} byte(s), {len(words)} dword(s)")
    if not words or words[0] != SHADER_MAGIC:
        print("   not a GCN shader binary (first dword is not 0xBEEB03FF)")
        return
    # Measured: the code stream starts at dword 2. Decoding from there walks
    # instruction to instruction and stops exactly at S_ENDPGM; starting at dword
    # 1 does not, so dword 1 is not code.
    print(f"   header: magic 0xBEEB03FF, word 1 = {words[1]:#x} (stage/version word)")
    at = 2
    hist: Counter = Counter()
    listing: list[tuple[int, str, str]] = []
    end = None
    while at < len(words):
        token = words[at]
        if token == 0 and all(w == 0 for w in words[at:]):
            break
        enc = encoding_of(token)
        op = opcode_of(token, enc)
        length = 2 if enc in LENGTH64 else 1
        if at + length > len(words):
            break
        hi = words[at + 1] if length == 2 else None
        text = describe(token, enc, op, hi)
        hist[(enc, op)] += 1
        listing.append((at * 4, enc, text))
        if enc == "SOPP" and op == 1:  # S_ENDPGM
            end = (at + 1) * 4
            break
        at += length
    for off, enc, text in listing:
        if verbose or enc != "SOPP":
            print(f"   {off:#06x} {enc:<7} {text}")
    print(f"   {len(listing)} instruction(s); "
          + (f"code ends at byte {end} (S_ENDPGM)" if end else "no S_ENDPGM found"))
    print("   histogram:")
    for (enc, op), count in sorted(hist.items(), key=lambda kv: (-kv[1], kv[0])):
        name = NAMES.get(enc, {}).get(op, f"{enc}_{op}")
        print(f"     {enc:<7} {name:<24} x{count}")


# ---- PM4 command buffers ----------------------------------------------------

# The opcode names are the ones libgnmdriver.c uses (p2_gnm_opcode_name).
PM4 = {
    0x10: "IT_NOP", 0x27: "IT_DRAW_INDEX", 0x2D: "IT_DRAW_INDEX_AUTO",
    0x2E: "IT_DRAW_INDEX_2", 0x35: "IT_DRAW_INDEX_OFFSET_2", 0x3C: "IT_WAIT_REG_MEM",
    0x40: "IT_COPY_DATA", 0x41: "IT_CP_DMA", 0x46: "IT_EVENT_WRITE",
    0x47: "IT_EVENT_WRITE_EOP", 0x48: "IT_EVENT_WRITE_EOS", 0x49: "IT_RELEASE_MEM",
    0x50: "IT_DMA_DATA", 0x58: "IT_ACQUIRE_MEM", 0x5F: "IT_LOAD_SH_REG",
    0x68: "IT_SET_CONFIG_REG", 0x69: "IT_SET_CONTEXT_REG", 0x76: "IT_SET_SH_REG",
    0x77: "IT_SET_SH_REG_OFFSET", 0x79: "IT_SET_UCONFIG_REG", 0x81: "IT_WRITE_CONST_RAM",
    0x9B: "IT_SET_SH_REG_INDEX", 0xA0: "IT_SET_RESOURCES",
}
DRAW_OPS = {0x27, 0x2D, 0x2E, 0x35}

# Register indices this tool names. Only registers whose value was read and
# matched during the G0 measurement are listed; everything else is printed by
# number.
CONTEXT_REGS = {
    0x203: "DB_SHADER_CONTROL", 0x318: "CB_COLOR0_BASE", 0x31C: "CB_COLOR0_INFO",
    0x31D: "CB_COLOR0_ATTRIB", 0x31F: "CB_COLOR0_CM_MASK", 0x8F: "CB_SHADER_MASK",
}
SH_REGS = {0x08: "SPI_SHADER_PGM_LO_PS", 0x0A: "SPI_SHADER_PGM_RSRC1_PS",
           0x48: "SPI_SHADER_PGM_LO_VS", 0x4A: "SPI_SHADER_PGM_RSRC1_VS"}


def pm4_walk(words: list[int]):
    """Yields (offset_words, type, opcode, payload_words, total_words).

    The packet-length rule, settled in (dr) against the 39/28-dword binds this
    runtime writes and the guest's own packets: a type-3 packet is header + count + 2
    dwords (its count field is payload - 1). Evidence: the guest's one-value
    SET_CONTEXT_REG packets sit at a 12-byte stride with count 1 and a 2-dword
    payload; its two-value SET_SH_REG at +0x1dc has count 2 and a 3-dword payload and
    the next header follows at +0x1ec; IT_NOP carries no payload at all (32 of them
    end exactly at the zero gap at +0x9c, and 11 precede the ACQUIRE_MEM at +0x1218).

    Words that are not packets are skipped one dword at a time and yielded as a
    (-2, ...) record: PM4 has no type-1 packet, an IT_NOP always has a zero count
    field, an unknown type-3 opcode is not a packet, and a length that would run past
    the buffer is not one either. The engine writes its constant data inline
    (`+0x288` in the dumped buffer reads as the packet header 0xc0401000), so the walk
    has to step over those words rather than decode them as a length.
    """
    at = 0
    n = len(words)
    known = set(PM4)
    while at < n:
        head = words[at]
        if head == 0:
            nxt = at
            while nxt < n and words[nxt] == 0:
                nxt += 1
            if nxt == n:
                yield (at, -3, -1, [], nxt - at)
                return
            yield (at, -1, -1, [], nxt - at)
            at = nxt
            continue
        kind = head >> 30
        count = (head >> 16) & 0x3FFF
        op = (head >> 8) & 0xFF if kind == 3 else -1
        if kind == 3:
            total = 1 if op == 0x10 else 2 + count
            packet = op in known and not (op == 0x10 and count != 0)
        elif kind == 2:
            total, packet = 1 + count, True
        elif kind == 0:
            total, packet = 2 + count, count + 1 <= 256
        else:
            total, packet = 1, False
        if not packet or at + total > n:
            yield (at, -2, op, [], 1)
            at += 1
            continue
        yield (at, kind, op, words[at + 1:at + total], total)
        at += total


def dump_cb(path: str, verbose: bool) -> None:
    data = open(path, "rb").read()
    words = list(struct.unpack("<%dI" % (len(data) // 4), data[: len(data) // 4 * 4]))
    print(f"== {path}: {len(data)} byte(s), {len(words)} dword(s)")
    packets = draws = strays = 0
    end = "stream ends at the buffer end"
    for at, kind, op, payload, total in pm4_walk(words):
        if kind == -3:
            end = f"{total} zero dword(s) of padding stop the walk at +{at * 4:#x}"
        elif kind == -2:
            strays += 1
        elif kind != -1:
            packets += 1
            if kind == 3 and op in DRAW_OPS:
                draws += 1
    print(f"   {packets} packet(s), {draws} draw(s), {strays} word(s) of data skipped; {end}")
    for at, kind, op, payload, total in pm4_walk(words):
        if kind == -3:
            if verbose:
                print(f"   +{at * 4:#06x} {total} zero dword(s) of padding")
            break
        if kind == -1:
            if verbose:
                print(f"   +{at * 4:#06x} {total} zero dword(s)")
            continue
        if kind == -2:
            if verbose:
                print(f"   +{at * 4:#06x} {words[at]:08x} data word, not a packet")
            continue
        if kind == 3 and op in DRAW_OPS:
            count = payload[0] if payload else 0
            instances = payload[1] if len(payload) > 1 else 0
            print(f"   +{at * 4:#06x} {PM4.get(op, hex(op)):<22} "
                  f"{count} index(es), {instances} instance(s)")
        elif kind == 3 and op == 0x69:
            reg = payload[0] if payload else 0
            name = CONTEXT_REGS.get(reg, "")
            print(f"   +{at * 4:#06x} SET_CONTEXT_REG {reg:#05x} {name:<18} "
                  f"= {' '.join(f'{v:08x}' for v in payload[1:])}")
        elif kind == 3 and op == 0x76:
            reg = payload[0] if payload else 0
            name = SH_REGS.get(reg, "")
            vals = payload[1:]
            note = ""
            if reg in (0x08, 0x48) and len(vals) >= 2:
                prog = (vals[0] << 8) | ((vals[1] & 0xFF) << 40)
                note = f" -> program {prog:#x}"
            print(f"   +{at * 4:#06x} SET_SH_REG      {reg:#05x} {name:<18} "
                  f"= {' '.join(f'{v:08x}' for v in vals)}{note}")
        elif verbose:
            print(f"   +{at * 4:#06x} type {kind} op {PM4.get(op, hex(op) if op >= 0 else '-')}"
                  f" ({len(payload)} word(s))")


def main(argv: list[str]) -> int:
    if len(argv) < 2:
        print(__doc__)
        return 2
    verbose = "-v" in argv
    paths: list[str] = []
    for arg in argv[1:]:
        if arg == "-v":
            continue
        if os.path.isdir(arg):
            paths.extend(sorted(glob.glob(os.path.join(arg, "*.bin"))))
        else:
            paths.append(arg)
    if not paths:
        print("no .bin files found")
        return 1
    for path in paths:
        head = open(path, "rb").read(4)
        magic = struct.unpack("<I", head)[0] if len(head) == 4 else 0
        if magic == SHADER_MAGIC:
            dump_shader(path, verbose)
        else:
            dump_cb(path, verbose)
        print()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

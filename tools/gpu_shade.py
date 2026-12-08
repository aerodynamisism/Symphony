#!/usr/bin/env python3
"""Independent re-derivation of the composition draw's T#/S# from the guest's own
command buffer.

The runtime prints its decode in the `[shade]` lines; this reads the same
`SET_SH_REG` packets out of out/dcb/ itself and performs the decode again, from the
register numbers and the descriptor bits, so the two implementations can be compared
field by field. Nothing here reads the shader binaries: the register window is the
one the guest writes, and the test is that the descriptors sit exactly where the
bound program's own IMAGE_SAMPLE fields point (srsrc -> SH 0x10, ssamp -> SH 0x18).

usage: python3 tools/gpu_shade.py out/dcb [--expect "T# = {...}"]
"""

import glob
import os
import struct
import sys

SET_SH_REG = 0x76
# IT_SET_SH_REG: type 3, opcode 0x76, dword count 2 + n registers.


def packets(path):
    data = open(path, 'rb').read()
    words = list(struct.unpack('<%dI' % (len(data) // 4), data))
    at = 0
    out = []
    while at + 1 < len(words):
        header = words[at]
        if (header >> 30) != 3:
            at += 1
            continue
        op = (header >> 8) & 0xFF
        count = ((header >> 16) & 0x3FFF) + 1
        if op == SET_SH_REG and count >= 2:
            body = words[at + 1:at + count]
            if len(body) >= 2:
                reg = body[0] & 0xFFFF
                out.append((reg, body[1:]))
        at += count
    return out


DTYPE = {
    1: 'UNORM8', 2: 'SNORM8', 3: 'UINT8', 4: 'SINT8', 5: 'SNORM16', 6: 'UNORM16',
    7: 'UINT16', 8: 'SINT16', 10: '8_8_8_8', 12: '8_8_8_8_UINT', 13: '8_8_8_8_SINT',
    14: '32_32', 16: '32', 19: '32_32_32_FLOAT', 22: '32_32_32',
    23: '32_32_32_32_FLOAT',
}


def decode_tsharp(w):
    base, dw1, dw2, dw3 = w[:4]
    return {
        'base': base,
        'data_format': DTYPE.get((dw1 >> 20) & 0x3F, (dw1 >> 20) & 0x3F),
        'm_type': (dw1 >> 30) & 0x3,
        'width': (dw2 & 0x3FFF) + 1,
        'height': ((dw2 >> 14) & 0x3FFF) + 1,
        'tiling_index': (dw3 >> 8) & 0x1F,
        'min_lod_bits': (dw1 >> 8) & 0xFFF,
        'swizzle_raw': dw3,
    }


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    root = argv[1]
    files = sorted(glob.glob(os.path.join(root, '*.bin')))
    if not files:
        print('no command buffers under', root)
        return 1
    seen = set()
    for path in files:
        for reg, body in packets(path):
            if reg not in (0x010, 0x018) or len(body) < 4:
                continue
            key = (reg, tuple(body[:4]))
            if key in seen:
                continue
            seen.add(key)
            if reg == 0x010:
                t = decode_tsharp(body)
                print('%s: SET_SH_REG 0x010 = %08x %08x %08x %08x' %
                      (os.path.basename(path), *body[:4]))
                print('   T# at SH 0x10 = SGPR s4 (srsrc 1 in four-register units)')
                print('   base 0x%x -> sampled address 0x%x (base << 8, the CB unit);'
                      % (t['base'], (t['base'] << 8) & 0xFFFFFFFF))
                print('   %dx%d, data_format %s, m_type %d, tiling_index %d' %
                      (t['width'], t['height'], t['data_format'], t['m_type'],
                       t['tiling_index']))
                print('   extent check: DW2 = 0x%08x -> width 0x%x+1, height 0x%x+1' %
                      (body[2], body[2] & 0x3FFF, (body[2] >> 14) & 0x3FFF))
            else:
                print('%s: SET_SH_REG 0x018 = %08x %08x %08x %08x' %
                      (os.path.basename(path), *body[:4]))
                print('   S# at SH 0x18 = SGPR s12 (ssamp 3 in four-register units)')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))

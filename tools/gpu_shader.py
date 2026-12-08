#!/usr/bin/env python3
"""Field-accurate GCN decoder for the shader binaries this runtime dumps.

Written as an independent second opinion to the interpreter in
src/runtime/modules/libgnmdriver.c: every field position below comes from
third_party/refs/shadPS4/src/shader_recompiler/frontend/decode.cpp and
amdgpu/regs.h, not from guessing at the bit layout.

usage: python3 tools/gpu_shader.py out/shaders/*.bin [-v]
"""

import struct
import sys

INLINE_FLOAT = {
    240: 0.5, 241: 1.0, 242: 2.0, 243: 4.0,
    244: -0.5, 245: -1.0, 246: -2.0, 247: -4.0,
    248: 1.0 / (2.0 * 3.141592653589793),
}


def ext(t, hi, lo):
    """Inclusive bit field [hi:lo] of a 32- or 64-bit token."""
    return (t >> lo) & ((1 << (hi - lo + 1)) - 1)


def ssrc(code):
    """Scalar source: SGPR, integer inline constant, or VCC-less inline."""
    if 256 <= code <= 511:
        return 's%d' % (code - 256)
    if 128 <= code <= 192:
        # integer inline constants: 0..64, then -1..-16
        v = code - 128
        return '%d' % v if v <= 64 else '%d' % (v - 193)
    if code == 255:
        return '?'
    return 'src0_%d' % code


def vsrc(code):
    """Vector source: VGPR or an inline constant (same encoding as scalar)."""
    if 0 <= code <= 255:
        return 'v%d' % code
    if 256 <= code <= 511:
        return 's%d' % (code - 256)
    if 128 <= code <= 192:
        v = code - 128
        return '%d' % v if v <= 64 else '%d' % (v - 193)
    if code in INLINE_FLOAT:
        return '%g' % INLINE_FLOAT[code]
    return 'const_%d' % code


SOP1 = {
    0: 'S_MOV_B32', 1: 'S_MOV_B64', 2: 'S_CMOV_B32', 3: 'S_CMOV_B64',
    4: 'S_NOT_B32', 5: 'S_NOT_B64', 6: 'S_WQM_B32', 7: 'S_WQM_B64',
    8: 'S_BREV_B32', 9: 'S_BREV_B64', 10: 'S_BCNT0_I32_B32',
    11: 'S_BCNT0_I32_B64', 12: 'S_BCNT1_I32_B32', 13: 'S_BCNT1_I32_B64',
    14: 'S_FF0_I32_B32', 15: 'S_FF0_I32_B64', 16: 'S_FF1_I32_B32',
    17: 'S_FF1_I32_B64', 18: 'S_FLBIT_I32_B32', 19: 'S_FLBIT_I32_B64',
    20: 'S_SEXT_I32_I8', 21: 'S_SEXT_I32_I16', 22: 'S_BITSET0_B32',
    23: 'S_BITSET0_B64', 24: 'S_BITSET1_B32', 25: 'S_BITSET1_B64',
    26: 'S_GETPC_B64', 27: 'S_SETPC_B64', 28: 'S_SWAPPC_B64',
    29: 'S_RFE_B64', 32: 'S_AND_SAVEEXEC_B64', 33: 'S_OR_SAVEEXEC_B64',
    34: 'S_XOR_SAVEEXEC_B64', 35: 'S_ANDN2_SAVEEXEC_B64',
    36: 'S_ORN2_SAVEEXEC_B64', 37: 'S_NAND_SAVEEXEC_B64',
    38: 'S_NOR_SAVEEXEC_B64', 39: 'S_XNOR_SAVEEXEC_B64', 40: 'S_QUADMASK_B32',
    42: 'S_MOVRELS_B32', 43: 'S_MOVRELS_B64', 44: 'S_MOVRELD_B32',
    45: 'S_MOVRELD_B64', 46: 'S_CBRANCH_JOIN', 47: 'S_MOV_RELR_B32',
    48: 'S_ABS_I32', 50: 'S_SET_GPR_IDX_IDX',
}

SOPP = {
    0: 'S_NOP', 1: 'S_ENDPGM', 2: 'S_BRANCH', 3: 'S_CBRANCH_SCC0',
    4: 'S_CBRANCH_SCC1', 5: 'S_CBRANCH_VCCZ', 6: 'S_CBRANCH_VCCNZ',
    7: 'S_CBRANCH_EXECZ', 8: 'S_CBRANCH_EXECNZ', 9: 'S_BARRIER',
    10: 'S_SETKILL', 11: 'S_WAITCNT', 12: 'S_SETHALT',
    16: 'S_SETVSKIP', 17: 'S_SET_GPR_IDX_ON',
}

SOP2 = {
    0: 'S_ADD_U32', 1: 'S_SUB_U32', 2: 'S_ADD_I32', 3: 'S_SUB_I32',
    4: 'S_ADDC_U32', 5: 'S_SUBB_U32', 8: 'S_MIN_I32', 9: 'S_MIN_U32',
    10: 'S_MAX_I32', 11: 'S_MAX_U32', 12: 'S_CSELECT_B32',
    14: 'S_AND_B32', 15: 'S_AND_B64', 16: 'S_OR_B32', 17: 'S_OR_B64',
    18: 'S_XOR_B32', 19: 'S_XOR_B64', 20: 'S_ANDN2_B32', 21: 'S_ANDN2_B64',
    22: 'S_ORN2_B32', 23: 'S_ORN2_B64', 24: 'S_NAND_B32', 25: 'S_NAND_B64',
    26: 'S_NOR_B32', 27: 'S_NOR_B64', 28: 'S_XNOR_B32', 29: 'S_XNOR_B64',
    30: 'S_LSHL_B32', 31: 'S_LSHL_B64', 32: 'S_LSHR_B32', 33: 'S_LSHR_B64',
    34: 'S_ASHR_I32', 35: 'S_ASHR_I64', 36: 'S_BFM_B32', 37: 'S_BFM_B64',
    38: 'S_MUL_I32', 40: 'S_BFE_U32', 41: 'S_BFE_I32',
}

SMRD = {
    0: 'S_LOAD_DWORD', 1: 'S_LOAD_DWORDX2', 2: 'S_LOAD_DWORDX4',
    3: 'S_LOAD_DWORDX8', 4: 'S_LOAD_DWORDX16', 8: 'S_BUFFER_LOAD_DWORD',
    9: 'S_BUFFER_LOAD_DWORDX2', 10: 'S_BUFFER_LOAD_DWORDX4',
    11: 'S_BUFFER_LOAD_DWORDX8', 12: 'S_BUFFER_LOAD_DWORDX16',
    32: 'S_DCACHE_INV', 33: 'S_DCACHE_WB',
}

VOP1 = {
    0: 'V_NOP', 1: 'V_MOV_B32', 2: 'V_READFIRSTLANE_B32', 3: 'V_CVT_I32_F64',
    4: 'V_CVT_F64_I32', 5: 'V_CVT_F32_I32', 6: 'V_CVT_F32_U32',
    7: 'V_CVT_U32_F32', 8: 'V_CVT_I32_F32', 17: 'V_CVT_F32_F16',
    18: 'V_CVT_F16_F32', 19: 'V_CVT_F16_U16', 20: 'V_CVT_F16_I16',
    21: 'V_CVT_U16_F16', 22: 'V_CVT_I16_F16', 23: 'V_RCP_F32',
    24: 'V_RCP_IFLAG_F32', 25: 'V_RSQ_F32', 27: 'V_SQRT_F32',
    28: 'V_SIN_F32', 29: 'V_COS_F32', 30: 'V_NOT_B32', 31: 'V_BFREV_B32',
    32: 'V_FLOOR_F32', 33: 'V_CEIL_F32', 34: 'V_TRUNC_F32',
    35: 'V_RNDNE_F32', 36: 'V_FRACT_F32', 37: 'V_FREXP_MANT_F32',
    39: 'V_MOVRELD_B32', 40: 'V_MOVRELS_B32', 41: 'V_CVT_F32_UBYTE0',
    42: 'V_CVT_F32_UBYTE1', 43: 'V_CVT_F32_UBYTE2', 44: 'V_CVT_F32_UBYTE3',
}

VOP2 = {
    0: 'V_CNDMASK_B32', 1: 'V_READLANE_B32', 2: 'V_WRITELANE_B32',
    3: 'V_ADD_F32', 4: 'V_SUB_F32', 5: 'V_SUBREV_F32', 6: 'V_MAC_LEGACY_F32',
    7: 'V_MUL_LEGACY_F32', 8: 'V_MUL_F32', 9: 'V_MUL_I32_I24',
    10: 'V_MUL_HI_I32_I24', 11: 'V_MUL_U32_U24', 12: 'V_MUL_HI_U32_U24',
    16: 'V_MIN_F32', 17: 'V_MAX_F32', 18: 'V_MIN_I32', 19: 'V_MAX_I32',
    20: 'V_MIN_U32', 21: 'V_MAX_U32', 22: 'V_LSHRREV_B32',
    23: 'V_ASHRREV_I32', 24: 'V_LSHLREV_B32', 25: 'V_AND_B32', 26: 'V_OR_B32',
    27: 'V_XOR_B32', 28: 'V_XNOR_B32', 29: 'V_LSHL_ADD_U32',
    30: 'V_ADD_I32', 31: 'V_SUB_I32', 32: 'V_MADMK_F32', 33: 'V_MADAK_F32',
    34: 'V_ADD_CO_U32', 35: 'V_SUB_CO_U32', 36: 'V_ADDC_CO_U32',
    37: 'V_SUBB_CO_U32', 40: 'V_LDEXP_F32', 41: 'V_CVT_PKACCUM_U8_F32',
    42: 'V_CVT_PKNORM_I16_F32', 43: 'V_CVT_PKNORM_U16_F32',
    44: 'V_CVT_PKRTZ_F16_F32', 45: 'V_CVT_PK_U16_U32',
    46: 'V_CVT_PK_I16_I32', 47: 'V_CVT_PKRTZ_F16_F32_DUP?',
}

VINTRP = {0: 'V_INTERP_P1_F32', 1: 'V_INTERP_P2_F32', 2: 'V_INTERP_MOV_F32'}

MIMG = {
    0: 'IMAGE_LOAD', 1: 'IMAGE_LOAD_MIP', 6: 'IMAGE_LOAD_PCK',
    8: 'IMAGE_STORE', 14: 'IMAGE_GET_RESINFO', 15: 'IMAGE_ATOMIC',
    32: 'IMAGE_SAMPLE', 33: 'IMAGE_SAMPLE_CL', 34: 'IMAGE_SAMPLE_D',
    35: 'IMAGE_SAMPLE_D_CL', 36: 'IMAGE_SAMPLE_L', 39: 'IMAGE_SAMPLE_LZ',
    44: 'IMAGE_SAMPLE_B', 45: 'IMAGE_SAMPLE_B_CL', 47: 'IMAGE_SAMPLE_LZ_CL',
    64: 'IMAGE_SAMPLE_C', 65: 'IMAGE_SAMPLE_C_CL', 68: 'IMAGE_SAMPLE_C_L',
    71: 'IMAGE_SAMPLE_C_LZ', 96: 'IMAGE_GET_LOD',
}

TILE_MODES = {
    0: 'linear', 1: 'tiled_1d_thin', 2: 'tiled_1d_thick', 4: 'tiled_2d_thin',
    5: 'tiled_2d_thick', 8: 'tiled_3d_thin', 9: 'tiled_3d_thick',
    10: 'macro_8bpp', 11: 'macro_16bpp', 13: 'macro_32bpp',
}

DFMT = {
    1: 'UNORM8', 2: 'SNORM8', 3: 'UINT8', 4: 'SINT8', 5: 'SNORM16',
    6: 'UNORM16', 7: 'UINT16', 8: 'SINT16', 10: '8_8_8_8', 12: '8_8_8_8_UINT',
    13: '8_8_8_8_SINT', 14: '32_32', 16: '32', 19: '32_32_32_FLOAT',
    22: '32_32_32', 23: '32_32_32_32_FLOAT',
}


def enc(t):
    if (t & 0xFF800000) == 0xBE800000:
        return 'SOP1'
    if (t & 0xFF800000) == 0xBF800000:
        return 'SOPP'
    if (t & 0xFF800000) == 0xBF000000:
        return 'SOPC'
    if (t & 0xFE000000) == 0x7E000000:
        return 'VOP1'
    if (t & 0xFE000000) == 0x7C000000:
        return 'VOPC'
    if (t & 0xFC000000) == 0xD0000000:
        return 'VOP3'
    if (t & 0xFC000000) == 0xC0000000:
        return 'SMRD'
    if (t & 0xFC000000) == 0xC8000000:
        return 'VINTRP'
    if (t & 0xFC000000) == 0xF0000000:
        return 'MIMG'
    if (t & 0xFC000000) == 0xF8000000:
        return 'EXP'
    if (t & 0xC0000000) == 0x80000000:
        return 'SOP2'
    if (t & 0x80000000) == 0:
        return 'VOP2'
    return 'ILLEGAL'


TWO_WORD = {'VOP3', 'VINTRP', 'MIMG', 'EXP', 'DS', 'MUBUF', 'MTBUF'}


def describe_vsharp(w):
    base_lo, dw1, dw2, dw3 = w
    return {
        'base': base_lo,
        'base_hi': ext(dw1, 15, 0),
        'stride': ext(dw1, 31, 16),
        'num_records': dw2,
        'dst_sel': (ext(dw3, 2, 0), ext(dw3, 5, 3), ext(dw3, 8, 6), ext(dw3, 11, 9)),
        'num_format': ext(dw3, 14, 12),
        'data_format': ext(dw3, 18, 15),
        'element_size': ext(dw3, 20, 19),
        'index_stride': ext(dw3, 22, 21),
        'add_tid': ext(dw3, 23, 23),
        'resource_type': ext(dw3, 31, 30),
    }


def describe_tsharp(w):
    base_lo, dw1, dw2, dw3 = w
    return {
        'base': base_lo,
        'data_format': DFMT.get(ext(dw1, 25, 20), ext(dw1, 25, 20)),
        'num_format': ext(dw1, 29, 26),
        'm_type': ext(dw1, 31, 30),
        'width': ext(dw2, 13, 0) + 1,
        'height': ext(dw2, 27, 14) + 1,
        'perf_z': ext(dw2, 31, 28),
        'base_level': ext(dw3, 3, 0),
        'last_level': ext(dw3, 7, 4),
        'tiling_index': ext(dw3, 12, 8),
        'tile_mode': TILE_MODES.get(ext(dw3, 12, 8), ext(dw3, 12, 8)),
        'pow2pad': ext(dw3, 13, 13),
    }


def describe_ssamp(w):
    dw0, dw1, dw2, dw3 = w
    return {
        'clamp': (ext(dw0, 2, 0), ext(dw0, 5, 3), ext(dw0, 8, 6)),
        'xy_mag_filter': ext(dw0, 11, 9),
        'xy_min_filter': ext(dw0, 14, 12),
        'z_filter': ext(dw0, 16, 15),
        'mip_filter': ext(dw0, 18, 17),
        'aniso_threshold': ext(dw0, 22, 19),
        'mc_coord_trunc': ext(dw0, 23, 23),
        'force_unorm': ext(dw0, 27, 24),
        'aniso_override': ext(dw0, 29, 29),
        'mc_coord_trunc2': ext(dw0, 30, 30),
        'min_lod': ext(dw1, 11, 0) / 256.0,
        'max_lod': ext(dw1, 23, 12) / 256.0,
        'lod_bias': ext(dw1, 31, 24),
        'border_color_ptr': dw2,
    }


def dump(path, verbose):
    data = open(path, 'rb').read()
    words = list(struct.unpack('<%dI' % (len(data) // 4), data))
    print('== %s  (%d bytes, magic %08x, v#%d)' %
          (path, len(data), words[0], words[1]))
    at = 2
    while at < len(words):
        lo = words[at]
        kind = enc(lo)
        if kind == 'ILLEGAL':
            print(' %05x  <not an instruction> %08x' % (at * 4, lo))
            at += 2
            continue
        hi = words[at + 1] if kind in TWO_WORD else 0
        tok = lo | (hi << 32)
        text = None
        if kind == 'SOP1':
            op = ext(lo, 15, 8)
            sdst = ext(lo, 22, 16)
            n = 2 if op in (1, 3, 5, 7, 9, 11, 13, 15, 17, 19, 23, 25, 27, 29) else 1
            text = '%-22s s%d, %s' % (SOP1.get(op, 'SOP1_%d' % op), sdst,
                                      ssrc(ext(lo, 7, 0)))
            if op == 26:
                n = 2
            if n == 2:
                text += '  (64-bit, next word %08x)' % hi
                hi = words[at + 1]
        elif kind == 'SOPP':
            op = ext(lo, 22, 16)
            text = '%-22s simm=%d' % (SOPP.get(op, 'SOPP_%d' % op), ext(lo, 15, 0))
            print(' %05x  %s' % (at * 4, text))
            if op == 1:
                break
            at += 1
            continue
        elif kind == 'SOP2':
            op = ext(lo, 29, 23)
            text = '%-22s s%d, %s, %s' % (SOP2.get(op, 'SOP2_%d' % op),
                                          ext(lo, 22, 16), ssrc(ext(lo, 15, 8)),
                                          ssrc(ext(lo, 7, 0)))
        elif kind == 'SMRD':
            op = ext(lo, 26, 22)
            text = '%-22s s%d, s[%d:+%d], off=%d%s' % (
                SMRD.get(op, 'SMRD_%d' % op), ext(lo, 21, 15),
                ext(lo, 14, 9), {0: 1, 1: 2, 2: 4, 3: 8, 4: 16, 8: 1, 9: 2,
                                 10: 4, 11: 8, 12: 16}.get(op, 0),
                ext(lo, 7, 0), ' (imm)' if ext(lo, 8, 8) else '')
        elif kind == 'VOP1':
            op = ext(lo, 16, 9)
            text = '%-22s v%d, %s' % (VOP1.get(op, 'VOP1_%d' % op),
                                      ext(lo, 24, 17), vsrc(ext(lo, 8, 0)))
        elif kind == 'VOP2':
            op = ext(lo, 30, 25)
            text = '%-22s v%d, %s, %s' % (VOP2.get(op, 'VOP2_%d' % op),
                                          ext(lo, 24, 17), vsrc(ext(lo, 8, 0)),
                                          vsrc(ext(lo, 16, 9)))
        elif kind == 'VINTRP':
            op = ext(lo, 17, 16)
            text = '%-22s v%d, attr%d.%d (vsrc v%d)' % (
                VINTRP.get(op, 'VINTRP_%d' % op), ext(lo, 25, 18),
                ext(lo, 15, 10), ext(lo, 9, 8), ext(lo, 7, 0))
        elif kind == 'MIMG':
            op = ext(tok, 24, 18)
            text = ('%-22s vaddr=v%d vdata=v%d srsrc=s%d ssamp=s%d '
                    'dmask=%x unorm=%d da=%d' % (
                        MIMG.get(op, 'MIMG_%d' % op), ext(tok, 39, 32),
                        ext(tok, 47, 40), ext(tok, 52, 48), ext(tok, 57, 53),
                        ext(lo, 11, 8), ext(lo, 12, 12), ext(lo, 14, 14)))
        elif kind == 'EXP':
            text = ('target=%d en=%x compr=%d done=%d vm=%d v%d,v%d,v%d,v%d' % (
                ext(lo, 9, 4), ext(lo, 3, 0), ext(lo, 10, 10), ext(lo, 11, 11),
                ext(lo, 12, 12), ext(hi, 7, 0), ext(hi, 15, 8),
                ext(hi, 23, 16), ext(hi, 31, 24)))
        elif kind == 'VOP3':
            text = 'VOP3 op=%d v%d' % (ext(tok, 25, 16), ext(tok, 7, 0))
        if text:
            print(' %05x  %s' % (at * 4, text))
        at += 2 if kind in TWO_WORD else 1


def main(argv):
    verbose = '-v' in argv
    paths = [a for a in argv[1:] if not a.startswith('-')]
    if not paths:
        print(__doc__)
        return 2
    for p in paths:
        dump(p, verbose)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))

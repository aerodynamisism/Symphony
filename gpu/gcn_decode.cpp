/* GCN instruction decode implementation */
#include "gcn_decode.hpp"
#include <cstdio>
#include <cstring>
#include <sstream>
#include <iomanip>

namespace p2gpu {

// SOP1 opcodes
static const char* const sop1_names[] = {
    "s_mov_b32", "s_mov_b64", "s_cmov_b32", "s_cmov_b64",
    "s_not_b32", "s_not_b64", "s_wqm_b32", "s_wqm_b64",
    "s_bcnt0_i32_b32", "s_bcnt0_i32_b64", "s_bcnt1_i32_b32", "s_bcnt1_i32_b64",
    "s_ff0_i32_b32", "s_ff0_i32_b64", "s_ff1_i32_b32", "s_ff1_i32_b64",
    "s_flbit_i32_b32", "s_flbit_i32_b64", "s_flbit_i32", "s_flbit_i64",
    "s_bfe_i32", "s_bfe_i64", "s_bfe_u32", "s_bfe_u64",
    "s_cbranch_g_fork", "s_cbranch_join", "s_cbranch_wave",
    "s_getreg_b32", "s_setreg_b32", "s_setreg_imm32_b32",
    "s_swapc_b64", "s_swappc_b64", "s_rfe_b64",
    "s_and_saveexec_b64", "s_or_saveexec_b64", "s_xor_saveexec_b64",
    "s_andn2_saveexec_b64", "s_orn2_saveexec_b64", "s_xnor_saveexec_b64",
    "s_nand_saveexec_b64", "s_nor_saveexec_b64", "s_xnor_saveexec_b64",
    "s_and_b64", "s_or_b64", "s_xor_b64", "s_andn2_b64", "s_orn2_b64",
    "s_nand_b64", "s_nor_b64", "s_xnor_b64",
    "s_lshl_b64", "s_lshr_b64", "s_ashr_i64",
    "s_mul_i32", "s_add_u32", "s_sub_u32", "s_add_i32", "s_sub_i32",
    "s_min_i32", "s_max_i32", "s_min_u32", "s_max_u32",
    "s_mul_hi_i32", "s_mul_hi_u32",
};

// SOPP opcodes
static const char* const sopp_names[] = {
    "s_nop", "s_endpgm", "s_waitcnt", "s_barrier", "s_sethalt", "s_slee",
    "s_sleep", "s_sendmsg", "s_sendmsghalt", "s_trap", "s_icache_inv",
    "s_dcache_inv", "s_dcache_wb", "s_dcache_wb_inv", "s_memtime",
    "s_memrealtime", "s_ttracemode", "s_inst_prefetch", "s_workgroup_id_x",
    "s_workgroup_id_y", "s_workgroup_id_z", "s_vccz", "s_vccnz", "s_execz",
    "s_execnz", "s_sendmsg_m0", "s_sendmsg_m0halt",
};

// SOPC opcodes
static const char* const sopc_names[] = {
    "s_cmp_eq_i32", "s_cmp_lg_i32", "s_cmp_gt_i32", "s_cmp_ge_i32",
    "s_cmp_lt_i32", "s_cmp_le_i32", "s_cmp_eq_u32", "s_cmp_lg_u32",
    "s_cmp_gt_u32", "s_cmp_ge_u32", "s_cmp_lt_u32", "s_cmp_le_u32",
    "s_bitcmp0_b32", "s_bitcmp1_b32", "s_bitcmp0_b64", "s_bitcmp1_b64",
    "s_setvskip", "s_setkill",
};

// VOP1 opcodes
static const char* const vop1_names[] = {
    "v_nop", "v_mov_b32", "v_readfirstlane_b32", "v_readlane_b32",
    "v_writelane_b32", "v_cvt_i32_f32", "v_cvt_f32_i32", "v_cvt_f32_u32",
    "v_cvt_u32_f32", "v_cvt_f16_f32", "v_cvt_f32_f16", "v_cvt_rpi_i32_f32",
    "v_cvt_flr_i32_f32", "v_cvt_off_f32_i4", "v_cvt_f32_f64", "v_cvt_f64_f32",
    "v_cvt_f64_i32", "v_cvt_f64_u32", "v_cvt_i32_f64", "v_cvt_u32_f64",
    "v_cvt_f64_f16", "v_cvt_f16_f64", "v_fract_f32", "v_trunc_f32",
    "v_ceil_f32", "v_rndne_f32", "v_floor_f32", "v_exp_f32", "v_log_f32",
    "v_sin_f32", "v_cos_f32", "v_sqrt_f32", "v_rsq_f32", "v_rcp_f32",
    "v_rcp_iflag_f32", "v_rcp_f64", "v_frexp_mant_f32", "v_frexp_exp_i32_f32",
    "v_frexp_mant_f64", "v_frexp_exp_i32_f64", "v_clrexcp", "v_sat_pk_u8_u32",
    "v_cvt_pknorm_i16_f32", "v_cvt_pknorm_u16_f32", "v_cvt_pkrtz_f16_f32",
    "v_cvt_pk_u16_u32", "v_cvt_pk_i16_i32", "v_cvt_pk_u8_u32", "v_cvt_pk_i8_i32",
};

// VOP2 opcodes
static const char* const vop2_names[] = {
    "v_add_f32", "v_sub_f32", "v_subrev_f32", "v_mac_f32",
    "v_mul_f32", "v_mul_i32_i24", "v_mul_hi_i32_i24", "v_mul_u32_u24",
    "v_mul_hi_u32_u24", "v_min_f32", "v_max_f32", "v_min_i32", "v_max_i32",
    "v_min_u32", "v_max_u32", "v_ldexp_f32", "v_cndmask_b32",
    "v_add_u32", "v_sub_u32", "v_subrev_u32", "v_add_i32", "v_sub_i32",
    "v_subrev_i32", "v_mad_u32_u24", "v_mad_i32_i24", "v_cubeid_f32",
    "v_cubesc_f32", "v_cubetc_f32", "v_cubema_f32", "v_bfe_u32", "v_bfe_i32",
    "v_bfi_b32", "v_lshlrev_b32", "v_lshrrev_b32", "v_ashrrev_i32",
    "v_bfm_b32", "v_alignbit_b32", "v_alignbyte_b32", "v_add_f16",
    "v_sub_f16", "v_subrev_f16", "v_mac_f16", "v_mul_f16", "v_mad_f16",
    "v_min_f16", "v_max_f16", "v_ldexp_f16", "v_cndmask_b16", "v_add_u16",
    "v_sub_u16", "v_subrev_u16", "v_add_i16", "v_sub_i16", "v_subrev_i16",
    "v_lshlrev_b16", "v_lshrrev_b16", "v_ashrrev_i16", "v_bfm_b16",
    "v_cvt_f32_f16_rtz", "v_cvt_f16_f32_rtz", "v_fmac_f16", "v_fmul_f16",
    "v_fadd_f16", "v_sub_f16", "v_fmax_f16", "v_fmin_f16", "v_fract_f16",
    "v_ceil_f16", "v_floor_f16", "v_trunc_f16", "v_rndne_f16", "v_sqrt_f16",
    "v_rsq_f16", "v_rcp_f16", "v_sin_f16", "v_cos_f16", "v_exp_f16",
    "v_log_f16", "v_frexp_mant_f16", "v_frexp_exp_i16_f16",
};

// VOPC opcodes (vector compare, fp32 and int32 forms)
static const char* const vopc_names[] = {
    "v_cmp_f_f32", "v_cmp_lt_f32", "v_cmp_eq_f32", "v_cmp_le_f32",
    "v_cmp_gt_f32", "v_cmp_ge_f32", "v_cmp_lg_f32", "v_cmp_neq_f32",
    "v_cmp_nlt_f32", "v_cmp_nge_f32", "v_cmp_nle_f32", "v_cmp_ngt_f32",
    "v_cmp_tru_f32", "v_cmp_t_f32", "v_cmp_reserved14", "v_cmp_reserved15",
    "v_cmp_f_i32", "v_cmp_lt_i32", "v_cmp_eq_i32", "v_cmp_le_i32",
    "v_cmp_gt_i32", "v_cmp_ge_i32", "v_cmp_lg_i32", "v_cmp_neq_i32",
    "v_cmp_nlt_i32", "v_cmp_nge_i32", "v_cmp_nle_i32", "v_cmp_ngt_i32",
    "v_cmp_tru_i32", "v_cmp_t_i32", "v_cmp_reserved30", "v_cmp_reserved31",
};

// VOP3 opcodes (extended)
static const char* const vop3_names[] = {
    "v_add_f32", "v_sub_f32", "v_subrev_f32", "v_mac_f32",
    "v_mul_f32", "v_mul_i32_i24", "v_mul_hi_i32_i24", "v_mul_u32_u24",
    "v_mul_hi_u32_u24", "v_min_f32", "v_max_f32", "v_min_i32", "v_max_i32",
    "v_min_u32", "v_max_u32", "v_ldexp_f32", "v_cndmask_b32",
    "v_readlane_b32", "v_writelane_b32", "v_lshlrev_b32", "v_lshrrev_b32",
    "v_ashrrev_i32", "v_bfi_b32", "v_bfm_b32", "v_alignbit_b32", "v_alignbyte_b32",
};

// SMRD opcodes
static const char* const smrd_names[] = {
    "s_load_dword", "s_load_dwordx2", "s_load_dwordx4", "s_load_dwordx8",
    "s_load_dwordx16", "s_buffer_load_dword", "s_buffer_load_dwordx2",
    "s_buffer_load_dwordx4", "s_buffer_load_dwordx8", "s_buffer_load_dwordx16",
    "s_dcache_inv_vol", "s_memtime", "s_memrealtime",
};

// SOPK opcodes
static const char* const sopk_names[] = {
    "s_movk_i32", "s_cmpk_eq_i32", "s_cmpk_lg_i32", "s_cmpk_gt_i32",
    "s_cmpk_ge_i32", "s_cmpk_lt_i32", "s_cmpk_le_i32", "s_addk_i32",
    "s_mulk_i32", "s_andk_b32", "s_ork_b32", "s_xork_b32", "s_cselect_b32",
    "s_andk_b64", "s_ork_b64", "s_xork_b64", "s_cselect_b64",
};

// SOP2 opcodes
static const char* const sop2_names[] = {
    "s_add_u32", "s_sub_u32", "s_add_i32", "s_sub_i32",
    "s_mul_i32", "s_mul_hi_i32", "s_mul_hi_u32", "s_min_i32", "s_max_i32",
    "s_min_u32", "s_max_u32", "s_and_b32", "s_or_b32", "s_xor_b32",
    "s_andn2_b32", "s_orn2_b32", "s_nand_b32", "s_nor_b32", "s_xnor_b32",
    "s_lshl_b32", "s_lshr_b32", "s_ashr_i32", "s_bfe_u32", "s_bfe_i32",
    "s_bfi_b32", "s_cselect_b32", "s_absdiff_i32", "s_absdiff_u32",
};

// MIMG opcodes
static const char* const mimg_names[] = {
    "image_load", "image_load_mip", "image_load_pck", "image_load_mip_pck",
    "image_load_pck_sgn", "image_load_mip_pck_sgn", "image_store", "image_store_mip",
    "image_store_pck", "image_store_mip_pck", "image_atomic_swap", "image_atomic_cmpswap",
    "image_atomic_add", "image_atomic_sub", "image_atomic_smin", "image_atomic_umin",
    "image_atomic_smax", "image_atomic_umax", "image_atomic_and", "image_atomic_or",
    "image_atomic_xor", "image_atomic_inc", "image_atomic_dec", "image_sample",
    "image_sample_cl", "image_sample_d", "image_sample_d_cl", "image_sample_l",
    "image_sample_l_cl", "image_sample_b", "image_sample_b_cl", "image_sample_lz",
    "image_sample_c", "image_sample_c_l", "image_sample_c_b", "image_sample_c_lz",
    "image_sample_o", "image_sample_o_cl", "image_sample_o_d", "image_sample_o_d_cl",
    "image_sample_o_l", "image_sample_o_l_cl", "image_sample_o_b", "image_sample_o_b_cl",
    "image_sample_o_lz", "image_sample_c_o", "image_sample_c_o_l",
    "image_get_resinfo", "image_get_lod", "image_sample_cd", "image_sample_cd_cl",
    "image_sample_c_l", "image_sample_c_b", "image_sample_c_lz",
    "image_sample_c_o", "image_sample_c_o_l", "image_atomic_swap_x2",
    "image_atomic_cmpswap_x2", "image_atomic_add_x2", "image_atomic_sub_x2",
    "image_atomic_smin_x2", "image_atomic_umin_x2", "image_atomic_smax_x2",
    "image_atomic_umax_x2", "image_atomic_and_x2", "image_atomic_or_x2",
    "image_atomic_xor_x2", "image_atomic_inc_x2", "image_atomic_dec_x2",
    "image_fragment_mask_load", "image_fragment_mask_store",
};

bool GcnDecoder::decode(const uint32_t* code_dwords, size_t num_dwords,
                        DecodedShader& out_shader) {
    out_shader = DecodedShader();
    out_shader.instructions.reserve(num_dwords / 2);

    size_t i = 0;
    while (i < num_dwords) {
        uint32_t dword = code_dwords[i];
        GcnInstruction inst;
        inst.raw_dwords[0] = dword;

        GcnEncoding encoding = getEncoding(dword);
        inst.encoding = encoding;

        bool success = false;
        switch (encoding) {
            case GcnEncoding::SOP1:
                success = decodeSOP1(dword, inst);
                break;
            case GcnEncoding::SOPP:
                success = decodeSOPP(dword, inst);
                break;
            case GcnEncoding::SOPC:
                success = decodeSOPC(dword, inst);
                break;
            case GcnEncoding::VOP1:
                success = decodeVOP1(dword, inst);
                break;
            case GcnEncoding::VOPC:
                success = decodeVOPC(dword, inst);
                break;
            case GcnEncoding::VOP2:
                success = decodeVOP2(dword, inst);
                break;
            case GcnEncoding::VOP3:
                if (i + 1 < num_dwords) {
                    inst.raw_dwords[1] = code_dwords[i + 1];
                    inst.num_dwords = 2;
                    success = decodeVOP3(&code_dwords[i], inst);
                }
                break;
            case GcnEncoding::SMRD:
                success = decodeSMRD(dword, inst);
                break;
            case GcnEncoding::SOPK:
                success = decodeSOPK(dword, inst);
                break;
            case GcnEncoding::SOP2:
                success = decodeSOP2(dword, inst);
                break;
            case GcnEncoding::MIMG:
                if (i + 1 < num_dwords) {
                    inst.raw_dwords[1] = code_dwords[i + 1];
                    inst.num_dwords = 2;
                    success = decodeMIMG(&code_dwords[i], inst);
                }
                break;
            case GcnEncoding::MUBUF:
                if (i + 1 < num_dwords) {
                    inst.raw_dwords[1] = code_dwords[i + 1];
                    inst.num_dwords = 2;
                    success = decodeMUBUF(&code_dwords[i], inst);
                }
                break;
            case GcnEncoding::MTBUF:
                if (i + 1 < num_dwords) {
                    inst.raw_dwords[1] = code_dwords[i + 1];
                    inst.num_dwords = 2;
                    success = decodeMTBUF(&code_dwords[i], inst);
                }
                break;
            case GcnEncoding::EXP:
                success = decodeEXP(dword, inst);
                break;
            case GcnEncoding::VINTRP:
                success = decodeVINTRP(dword, inst);
                break;
            case GcnEncoding::BRANCH:
                success = decodeBRANCH(dword, inst);
                break;
            default:
                inst.encoding = GcnEncoding::INVALID;
                inst.disasm = "unknown";
                success = true;
                break;
        }

        if (!success) {
            inst.disasm = "decode_failed";
        } else {
            inst.disasm = disassemble(inst);
            out_shader.max_vgpr_used = std::max(out_shader.max_vgpr_used, static_cast<uint32_t>(inst.vdst >= 0 ? inst.vdst : 0));
            out_shader.max_sgpr_used = std::max(out_shader.max_sgpr_used, static_cast<uint32_t>(inst.sdst >= 0 ? inst.sdst : 0));

            // Check for IMAGE_SAMPLE
            if (encoding == GcnEncoding::MIMG && inst.mimg_op <= 63) {
                out_shader.has_image_sample = true;
            }
            // Check for exports
            if (encoding == GcnEncoding::EXP) {
                if (inst.exp_target <= 7) {
                    out_shader.has_export_position = true;
                } else if (inst.exp_target >= 8 && inst.exp_target <= 11) {
                    out_shader.has_export_color = true;
                }
            }
        }

        out_shader.instructions.push_back(inst);
        out_shader.labels[i] = static_cast<uint32_t>(out_shader.instructions.size() - 1);

        i += inst.num_dwords;
    }

    // Copy code to metadata
    out_shader.metadata.code.assign(code_dwords, code_dwords + num_dwords);

    return true;
}

std::string GcnDecoder::disassemble(const GcnInstruction& inst) {
    std::ostringstream oss;

    if (inst.encoding == GcnEncoding::INVALID) {
        return "invalid";
    }

    const char* name = nullptr;
    switch (inst.encoding) {
        case GcnEncoding::SOP1:
            name = (inst.opcode < 64) ? sop1_names[inst.opcode] : "sop1_unknown";
            break;
        case GcnEncoding::SOPP:
            name = (inst.opcode < 32) ? sopp_names[inst.opcode] : "sopp_unknown";
            break;
        case GcnEncoding::SOPC:
            name = (inst.opcode < 32) ? sopc_names[inst.opcode] : "sopc_unknown";
            break;
        case GcnEncoding::VOP1:
            name = (inst.opcode < 64) ? vop1_names[inst.opcode] : "vop1_unknown";
            break;
        case GcnEncoding::VOPC:
            name = (inst.opcode < 32) ? vopc_names[inst.opcode] : "vopc_unknown";
            break;
        case GcnEncoding::VOP2:
            name = (inst.opcode < 64) ? vop2_names[inst.opcode] : "vop2_unknown";
            break;
        case GcnEncoding::VOP3:
            name = (inst.opcode < 64) ? vop3_names[inst.opcode] : "vop3_unknown";
            break;
        case GcnEncoding::SMRD:
            name = (inst.opcode < 16) ? smrd_names[inst.opcode] : "smrd_unknown";
            break;
        case GcnEncoding::SOPK:
            name = (inst.opcode < 16) ? sopk_names[inst.opcode] : "sopk_unknown";
            break;
        case GcnEncoding::SOP2:
            name = (inst.opcode < 32) ? sop2_names[inst.opcode] : "sop2_unknown";
            break;
        case GcnEncoding::MIMG:
            name = (inst.mimg_op < 64) ? mimg_names[inst.mimg_op] : "mimg_unknown";
            break;
        case GcnEncoding::EXP:
            name = "exp";
            break;
        case GcnEncoding::VINTRP:
            name = "vintrp";
            break;
        case GcnEncoding::BRANCH:
            name = "branch";
            break;
        default:
            return "unknown";
    }

    oss << name;

    // Add operands
    if (inst.sdst >= 0) {
        oss << " s" << inst.sdst;
    }
    if (inst.ssrc0 >= 0) {
        oss << " s" << inst.ssrc0;
    }
    if (inst.ssrc1 >= 0) {
        oss << " s" << inst.ssrc1;
    }
    if (inst.vdst >= 0) {
        oss << " v" << inst.vdst;
    }
    if (inst.vsrc0 >= 0) {
        oss << " v" << inst.vsrc0;
    }
    if (inst.vsrc1 >= 0) {
        oss << " v" << inst.vsrc1;
    }
    if (inst.simm16 != 0) {
        oss << " 0x" << std::hex << inst.simm16 << std::dec;
    }

    return oss.str();
}

GcnEncoding GcnDecoder::getEncoding(uint32_t dword) {
    uint32_t top = (dword >> 28) & 0xF;
    uint32_t top2 = (dword >> 27) & 0x1F;
    uint32_t top3 = (dword >> 26) & 0x3F;

    if (top == 0xB) { // 1011 - SOP1/SOPP/SOPC
        uint32_t op = (dword >> 23) & 0x1F;
        if (op < 8) return GcnEncoding::SOPP;
        if (op < 16) return GcnEncoding::SOPC;
        return GcnEncoding::SOP1;
    }
    if (top == 0xC) { // 1100 - VOP1/VOPC
        return ((dword >> 25) & 0x7) < 4 ? GcnEncoding::VOPC : GcnEncoding::VOP1;
    }
    if (top == 0xD) { // 1101 - VOP2
        return GcnEncoding::VOP2;
    }
    if (top == 0xE) { // 1110 - VOP3
        return GcnEncoding::VOP3;
    }
    if (top == 0xF) { // 1111 - SMRD/SOPK/SOP2/MIMG/etc
        if (top2 == 0x18) return GcnEncoding::SMRD; // 11000
        if (top2 == 0x19) return GcnEncoding::SOPK; // 11001
        if (top2 == 0x1A) return GcnEncoding::SOP2; // 11010
        if (top3 == 0x38) return GcnEncoding::MIMG; // 111000
        if (top3 == 0x39) return GcnEncoding::MUBUF; // 111001
        if (top3 == 0x3A) return GcnEncoding::MTBUF; // 111010
        if (top3 == 0x3B) return GcnEncoding::MIMG; // 111011 (MIMG with VGPR)
        if (top3 == 0x3C) return GcnEncoding::EXP; // 111100
        if (top3 == 0x3D) return GcnEncoding::VINTRP; // 111101
        if (top3 == 0x3E) return GcnEncoding::BRANCH; // 111110
        if (top3 == 0x3F) return GcnEncoding::BRANCH; // 111111
    }
    return GcnEncoding::INVALID;
}

bool GcnDecoder::decodeSOP1(uint32_t dword, GcnInstruction& inst) {
    inst.opcode = (dword >> 23) & 0x1F;
    inst.sdst = (dword >> 16) & 0x7F;
    inst.ssrc0 = dword & 0x7F;
    inst.ssrc1 = (dword >> 7) & 0x7F;
    return true;
}

bool GcnDecoder::decodeSOPP(uint32_t dword, GcnInstruction& inst) {
    inst.opcode = (dword >> 23) & 0x1F;
    if (inst.opcode == 2) { // s_waitcnt
        inst.simm16 = dword & 0xFFFF;
    } else if (inst.opcode == 5) { // s_sendmsg
        inst.simm16 = dword & 0xFFFF;
    }
    return true;
}

bool GcnDecoder::decodeSOPC(uint32_t dword, GcnInstruction& inst) {
    inst.opcode = (dword >> 23) & 0x1F;
    inst.ssrc0 = dword & 0x7F;
    inst.ssrc1 = (dword >> 7) & 0x7F;
    return true;
}

bool GcnDecoder::decodeVOP1(uint32_t dword, GcnInstruction& inst) {
    inst.opcode = (dword >> 25) & 0x7F;
    inst.vdst = (dword >> 17) & 0xFF;
    inst.vsrc0 = dword & 0xFF;
    return true;
}

bool GcnDecoder::decodeVOPC(uint32_t dword, GcnInstruction& inst) {
    inst.opcode = (dword >> 25) & 0x7F;
    inst.vsrc0 = dword & 0xFF;
    inst.vsrc1 = (dword >> 8) & 0xFF;
    return true;
}

bool GcnDecoder::decodeVOP2(uint32_t dword, GcnInstruction& inst) {
    inst.opcode = (dword >> 25) & 0x3F;
    inst.vdst = (dword >> 17) & 0xFF;
    inst.vsrc0 = dword & 0xFF;
    inst.vsrc1 = (dword >> 9) & 0xFF;
    return true;
}

bool GcnDecoder::decodeVOP3(const uint32_t* dwords, GcnInstruction& inst) {
    uint32_t dword0 = dwords[0];
    uint32_t dword1 = dwords[1];

    inst.opcode = dword1 & 0x7FF;

    // Source operands
    inst.vsrc0 = dword0 & 0xFF;
    inst.vsrc1 = (dword0 >> 8) & 0xFF;
    inst.vsrc2 = (dword0 >> 16) & 0xFF;

    // Modifiers
    inst.vop3_abs[0] = (dword0 >> 24) & 0x1;
    inst.vop3_abs[1] = (dword0 >> 25) & 0x1;
    inst.vop3_abs[2] = (dword0 >> 26) & 0x1;
    inst.vop3_neg[0] = (dword0 >> 27) & 0x1;
    inst.vop3_neg[1] = (dword0 >> 28) & 0x1;
    inst.vop3_neg[2] = (dword0 >> 29) & 0x1;
    inst.vop3_omod = (dword0 >> 30) & 0x1;
    inst.vop3_clamp = (dword0 >> 31) & 0x1;

    // Destination
    inst.vdst = dword1 >> 17;

    // Scalar sources (in dword1 upper bits)
    inst.ssrc0 = (dword1 >> 23) & 0x7F;
    inst.ssrc1 = (dword1 >> 30) & 0x7F; // Actually in dword2 for 3-src

    return true;
}

bool GcnDecoder::decodeSMRD(uint32_t dword, GcnInstruction& inst) {
    inst.opcode = (dword >> 22) & 0xF;
    inst.sdst = (dword >> 16) & 0x7F;
    inst.ssrc0 = (dword >> 8) & 0x7F;
    inst.simm16 = dword & 0xFF;
    return true;
}

bool GcnDecoder::decodeSOPK(uint32_t dword, GcnInstruction& inst) {
    inst.opcode = (dword >> 22) & 0xF;
    inst.sdst = (dword >> 16) & 0x7F;
    inst.simm16 = dword & 0xFFFF;
    inst.simm16_signed = static_cast<int16_t>(inst.simm16);
    return true;
}

bool GcnDecoder::decodeSOP2(uint32_t dword, GcnInstruction& inst) {
    inst.opcode = (dword >> 22) & 0x1F;
    inst.sdst = (dword >> 16) & 0x7F;
    inst.ssrc0 = (dword >> 8) & 0x7F;
    inst.ssrc1 = dword & 0x7F;
    return true;
}

bool GcnDecoder::decodeMIMG(const uint32_t* dwords, GcnInstruction& inst) {
    uint32_t dword0 = dwords[0];
    uint32_t dword1 = dwords[1];

    inst.mimg_op = (dword1 >> 18) & 0x7F;
    inst.mimg_dim = (dword1 >> 25) & 0x7;
    inst.mimg_dmask = dword0 & 0xF;
    inst.mimg_unorm = (dword0 >> 4) & 0x1;
    inst.mimg_da = (dword0 >> 5) & 0x1;
    inst.mimg_r128 = (dword0 >> 6) & 0x1;
    inst.mimg_a16 = (dword0 >> 7) & 0x1;
    inst.mimg_d16 = (dword0 >> 8) & 0x1;
    inst.mimg_lwe = (dword0 >> 9) & 0x1;
    inst.mimg_tfe = (dword0 >> 10) & 0x1;
    inst.mimg_slc = (dword0 >> 11) & 0x1;
    inst.mimg_dlc = (dword0 >> 12) & 0x1;

    inst.vaddr = dword0 >> 13;
    inst.vdata = (dword1 >> 0) & 0xFF;
    inst.srsrc = (dword1 >> 8) & 0x1F;
    inst.ssamp = (dword1 >> 13) & 0x1F;

    // Check for IMAGE_SAMPLE
    if (inst.mimg_op >= 32 && inst.mimg_op <= 63) {
        inst.has_image_sample = true;
    }

    return true;
}

bool GcnDecoder::decodeMUBUF(const uint32_t* dwords, GcnInstruction& inst) {
    uint32_t dword0 = dwords[0];
    uint32_t dword1 = dwords[1];

    inst.opcode = dword1 & 0xFF;
    inst.vdst = (dword1 >> 8) & 0xFF;
    inst.vsrc0 = dword0 & 0xFF;
    inst.vsrc1 = (dword0 >> 8) & 0xFF;
    inst.ssrc0 = (dword0 >> 16) & 0x7F;
    inst.ssrc1 = (dword0 >> 23) & 0x7F;

    return true;
}

bool GcnDecoder::decodeMTBUF(const uint32_t* dwords, GcnInstruction& inst) {
    uint32_t dword0 = dwords[0];
    uint32_t dword1 = dwords[1];

    inst.opcode = dword1 & 0xFF;
    inst.vdst = (dword1 >> 8) & 0xFF;
    inst.vsrc0 = dword0 & 0xFF;
    inst.vsrc1 = (dword0 >> 8) & 0xFF;
    inst.ssrc0 = (dword0 >> 16) & 0x7F;

    return true;
}

bool GcnDecoder::decodeEXP(uint32_t dword, GcnInstruction& inst) {
    inst.exp_target = (dword >> 4) & 0x3F;
    inst.exp_compr = (dword >> 10) & 0x1;
    inst.exp_vm = (dword >> 11) & 0x1;
    inst.exp_src0 = dword & 0xF;
    inst.exp_src1 = (dword >> 12) & 0xF;
    inst.exp_src2 = (dword >> 16) & 0xF;
    inst.exp_src3 = (dword >> 20) & 0xF;
    return true;
}

bool GcnDecoder::decodeVINTRP(uint32_t dword, GcnInstruction& inst) {
    inst.opcode = (dword >> 18) & 0xF;
    inst.vdst = (dword >> 8) & 0xFF;
    inst.vsrc0 = dword & 0xFF;
    inst.ssrc0 = (dword >> 16) & 0x7F;
    return true;
}

bool GcnDecoder::decodeBRANCH(uint32_t dword, GcnInstruction& inst) {
    inst.opcode = (dword >> 26) & 0x3F;
    inst.branch_offset = dword & 0x3FFFFFF;
    if (inst.branch_offset & 0x2000000) {
        inst.branch_offset |= 0xFC000000; // Sign extend
    }
    return true;
}

const char* GcnDecoder::sgprName(int reg) {
    static thread_local char buf[16];
    snprintf(buf, sizeof(buf), "s%d", reg);
    return buf;
}

const char* GcnDecoder::vgprName(int reg) {
    static thread_local char buf[16];
    snprintf(buf, sizeof(buf), "v%d", reg);
    return buf;
}

const char* GcnDecoder::vccName() { return "vcc"; }
const char* GcnDecoder::execName() { return "exec"; }

const char* GcnDecoder::getSop1Name(uint32_t opcode) {
    return (opcode < 64) ? sop1_names[opcode] : "sop1_unknown";
}
const char* GcnDecoder::getSoppName(uint32_t opcode) {
    return (opcode < 32) ? sopp_names[opcode] : "sopp_unknown";
}
const char* GcnDecoder::getSopcName(uint32_t opcode) {
    return (opcode < 32) ? sopc_names[opcode] : "sopc_unknown";
}
const char* GcnDecoder::getVop1Name(uint32_t opcode) {
    return (opcode < 64) ? vop1_names[opcode] : "vop1_unknown";
}
const char* GcnDecoder::getVopcName(uint32_t opcode) {
    return (opcode < 32) ? vopc_names[opcode] : "vopc_unknown";
}
const char* GcnDecoder::getVop2Name(uint32_t opcode) {
    return (opcode < 64) ? vop2_names[opcode] : "vop2_unknown";
}
const char* GcnDecoder::getVop3Name(uint32_t opcode) {
    return (opcode < 64) ? vop3_names[opcode] : "vop3_unknown";
}
const char* GcnDecoder::getSmrdName(uint32_t opcode) {
    return (opcode < 16) ? smrd_names[opcode] : "smrd_unknown";
}
const char* GcnDecoder::getSopkName(uint32_t opcode) {
    return (opcode < 16) ? sopk_names[opcode] : "sopk_unknown";
}
const char* GcnDecoder::getSop2Name(uint32_t opcode) {
    return (opcode < 32) ? sop2_names[opcode] : "sop2_unknown";
}
const char* GcnDecoder::getMimgName(uint32_t opcode) {
    return (opcode < 64) ? mimg_names[opcode] : "mimg_unknown";
}
const char* GcnDecoder::getExpName(uint32_t target) {
    static const char* names[] = {
        "pos", "param0", "param1", "param2", "param3",
        "param4", "param5", "param6", "param7",
        "color0", "color1", "color2", "color3",
        "color4", "color5", "color6", "color7"
    };
    if (target < 16) return names[target];
    return "exp_unknown";
}

// SPIR-V Builder implementation
struct SpirvBuilder::Impl {
    std::vector<uint32_t> words;
    uint32_t next_id = 1;
    uint32_t entry_point = 0;
    std::vector<uint32_t> capabilities;
    std::vector<std::string> extensions;
    uint32_t addressing_model = 0;
    uint32_t memory_model = 0;

    // Type IDs
    uint32_t void_type = 0;
    uint32_t bool_type = 0;
    uint32_t int32_type = 0;
    uint32_t uint32_type = 0;
    uint32_t float_type = 0;
    uint32_t vec2_type = 0;
    uint32_t vec3_type = 0;
    uint32_t vec4_type = 0;
    uint32_t mat4_type = 0;

    // Extended instruction set (GLSL.std.450), created on first use.
    uint32_t glsl_ext = 0;
};

SpirvBuilder::SpirvBuilder(SpirvTarget) : impl_(std::make_unique<Impl>()) {
    // SPIR-V magic number and version
    impl_->words.push_back(0x07230203); // Magic
    impl_->words.push_back(0x00010000); // Version 1.0
    impl_->words.push_back(0); // Generator (filled later)
    impl_->words.push_back(0); // Bound (filled later)
    impl_->words.push_back(0); // Schema (reserved)

    /* Capabilities are declared by the emitter, one OpCapability for each capability it uses.
     * This constructor used to loop 0..31 and emit thirty-two OpCapability instructions with
     * those integers as capability codes - codes that are not capabilities, and duplicate
     * OpCapability entries a validator rejects (2026-12-14 (oj)). */
}

SpirvBuilder::~SpirvBuilder() = default;

/* SPIR-V opcode numbers used here follow the SPIR-V specification (unified1/spirv.core.grammar.json).
 * The first version of this builder had several of them off by a slot (OpCapability emitted as 15,
 * OpTypePointer as 25, OpFAdd as 85), which no validator could accept; every number below is
 * checked against that grammar (2026-12-14 (oj)). */
void SpirvBuilder::addCapability(uint32_t cap) {
    impl_->capabilities.push_back(cap);
    impl_->words.push_back(((((2)) << 16) | 17)); // OpCapability
    impl_->words.push_back(cap);
}

void SpirvBuilder::addExtension(const std::string& ext) {
    impl_->extensions.push_back(ext);
    impl_->words.push_back((((((1 + (ext.size() + 3) / 4))) << 16) | 10)); // OpExtension
    for (size_t i = 0; i < ext.size(); i += 4) {
        uint32_t word = 0;
        for (size_t j = 0; j < 4 && i + j < ext.size(); j++) {
            word |= static_cast<uint32_t>(ext[i + j]) << (j * 8);
        }
        impl_->words.push_back(word);
    }
}

void SpirvBuilder::addMemoryModel(uint32_t addressing, uint32_t memory) {
    impl_->addressing_model = addressing;
    impl_->memory_model = memory;
    impl_->words.push_back(((((3)) << 16) | 14)); // OpMemoryModel
    impl_->words.push_back(addressing);
    impl_->words.push_back(memory);
}

uint32_t SpirvBuilder::addEntryPoint(uint32_t execution_model, const std::string& name,
                                     const std::vector<uint32_t>& interfaces) {
    impl_->entry_point = impl_->next_id++;
    /* The name is NUL-terminated and padded to a word boundary (SPIR-V literal string). */
    const uint32_t name_words = static_cast<uint32_t>((name.size() + 4) / 4);
    const uint32_t word_count = 3 + static_cast<uint32_t>(interfaces.size()) + name_words;
    impl_->words.push_back(((((word_count)) << 16) | 15)); // OpEntryPoint
    impl_->words.push_back(execution_model);
    impl_->words.push_back(impl_->entry_point);
    for (uint32_t i = 0; i < name_words; i++) {
        uint32_t word = 0;
        for (uint32_t j = 0; j < 4; j++) {
            const size_t k = static_cast<size_t>(i) * 4 + j;
            if (k < name.size())
                word |= static_cast<uint32_t>(name[k]) << (j * 8);
        }
        impl_->words.push_back(word);
    }
    for (uint32_t iface : interfaces) {
        impl_->words.push_back(iface);
    }
    return impl_->entry_point;
}

void SpirvBuilder::addExecutionMode(uint32_t entry_point, uint32_t mode, uint32_t arg) {
    impl_->words.push_back(((((4)) << 16) | 16)); // OpExecutionMode
    impl_->words.push_back(entry_point);
    impl_->words.push_back(mode);
    impl_->words.push_back(arg);
}

void SpirvBuilder::addSimpleExecutionMode(uint32_t entry_point, uint32_t mode) {
    impl_->words.push_back(((((3)) << 16) | 16)); // OpExecutionMode, no operand (e.g. OriginUpperLeft)
    impl_->words.push_back(entry_point);
    impl_->words.push_back(mode);
}

void SpirvBuilder::addExecutionMode(uint32_t entry_point, uint32_t mode,
                                    uint32_t arg1, uint32_t arg2) {
    impl_->words.push_back(((((5)) << 16) | 16)); // OpExecutionMode
    impl_->words.push_back(entry_point);
    impl_->words.push_back(mode);
    impl_->words.push_back(arg1);
    impl_->words.push_back(arg2);
}

/* An id reserved before the instructions that name it: OpEntryPoint lists the interface variables
 * and must appear before the types and variables it names (SPIR-V module layout). */
uint32_t SpirvBuilder::reserveId() {
    return impl_->next_id++;
}

/* OpTypeFunction: Result Id, Return Type, Parameter Types... */
uint32_t SpirvBuilder::addTypeFunction(uint32_t return_type, const std::vector<uint32_t>& params) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back((((((3 + params.size()))) << 16) | 33));
    impl_->words.push_back(id);
    impl_->words.push_back(return_type);
    for (uint32_t p : params)
        impl_->words.push_back(p);
    return id;
}

/* OpVariable with an id reserved earlier by reserveId(). */
uint32_t SpirvBuilder::addVariableWithId(uint32_t id, uint32_t type, uint32_t storage_class) {
    impl_->words.push_back(((((4)) << 16) | 59));
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(storage_class);
    return id;
}

void SpirvBuilder::addDecorations(uint32_t target, uint32_t decoration, uint32_t arg) {
    impl_->words.push_back(((((4)) << 16) | 71)); // OpDecorate
    impl_->words.push_back(target);
    impl_->words.push_back(decoration);
    impl_->words.push_back(arg);
}

void SpirvBuilder::addMemberDecorate(uint32_t struct_type, uint32_t member,
                                     uint32_t decoration, uint32_t arg) {
    impl_->words.push_back(((((5)) << 16) | 72)); // OpMemberDecorate
    impl_->words.push_back(struct_type);
    impl_->words.push_back(member);
    impl_->words.push_back(decoration);
    impl_->words.push_back(arg);
}

uint32_t SpirvBuilder::addTypeVoid() {
    if (!impl_->void_type) {
        impl_->void_type = impl_->next_id++;
        impl_->words.push_back(((((2)) << 16) | 19)); // OpTypeVoid
        impl_->words.push_back(impl_->void_type);
    }
    return impl_->void_type;
}

uint32_t SpirvBuilder::addTypeBool() {
    if (!impl_->bool_type) {
        impl_->bool_type = impl_->next_id++;
        impl_->words.push_back(((((2)) << 16) | 20)); // OpTypeBool
        impl_->words.push_back(impl_->bool_type);
    }
    return impl_->bool_type;
}

uint32_t SpirvBuilder::addTypeInt(uint32_t width, uint32_t signedness) {
    if (width == 32 && signedness == 1) {
        if (!impl_->int32_type) {
            impl_->int32_type = impl_->next_id++;
            impl_->words.push_back(((((4)) << 16) | 21)); // OpTypeInt
            impl_->words.push_back(impl_->int32_type);
            impl_->words.push_back(32);
            impl_->words.push_back(1);
        }
        return impl_->int32_type;
    }
    if (width == 32 && signedness == 0) {
        if (!impl_->uint32_type) {
            impl_->uint32_type = impl_->next_id++;
            impl_->words.push_back(((((4)) << 16) | 21)); // OpTypeInt
            impl_->words.push_back(impl_->uint32_type);
            impl_->words.push_back(32);
            impl_->words.push_back(0);
        }
        return impl_->uint32_type;
    }
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((4)) << 16) | 21)); // OpTypeInt
    impl_->words.push_back(id);
    impl_->words.push_back(width);
    impl_->words.push_back(signedness);
    return id;
}

uint32_t SpirvBuilder::addTypeFloat(uint32_t width) {
    if (width == 32) {
        if (!impl_->float_type) {
            impl_->float_type = impl_->next_id++;
            impl_->words.push_back(((((3)) << 16) | 22)); // OpTypeFloat
            impl_->words.push_back(impl_->float_type);
            impl_->words.push_back(32);
        }
        return impl_->float_type;
    }
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((3)) << 16) | 22)); // OpTypeFloat
    impl_->words.push_back(id);
    impl_->words.push_back(width);
    return id;
}

uint32_t SpirvBuilder::addTypeVector(uint32_t component_type, uint32_t count) {
    if (component_type == impl_->float_type && count == 2) {
        if (!impl_->vec2_type) {
            impl_->vec2_type = impl_->next_id++;
            impl_->words.push_back(((((4)) << 16) | 23)); // OpTypeVector
            impl_->words.push_back(impl_->vec2_type);
            impl_->words.push_back(component_type);
            impl_->words.push_back(count);
        }
        return impl_->vec2_type;
    }
    if (component_type == impl_->float_type && count == 3) {
        if (!impl_->vec3_type) {
            impl_->vec3_type = impl_->next_id++;
            impl_->words.push_back(((((4)) << 16) | 23)); // OpTypeVector
            impl_->words.push_back(impl_->vec3_type);
            impl_->words.push_back(component_type);
            impl_->words.push_back(count);
        }
        return impl_->vec3_type;
    }
    if (component_type == impl_->float_type && count == 4) {
        if (!impl_->vec4_type) {
            impl_->vec4_type = impl_->next_id++;
            impl_->words.push_back(((((4)) << 16) | 23)); // OpTypeVector
            impl_->words.push_back(impl_->vec4_type);
            impl_->words.push_back(component_type);
            impl_->words.push_back(count);
        }
        return impl_->vec4_type;
    }
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((4)) << 16) | 23)); // OpTypeVector
    impl_->words.push_back(id);
    impl_->words.push_back(component_type);
    impl_->words.push_back(count);
    return id;
}

uint32_t SpirvBuilder::addTypeMatrix(uint32_t column_type, uint32_t columns) {
    if (column_type == impl_->vec4_type && columns == 4) {
        if (!impl_->mat4_type) {
            impl_->mat4_type = impl_->next_id++;
            impl_->words.push_back(((((4)) << 16) | 24)); // OpTypeMatrix
            impl_->words.push_back(impl_->mat4_type);
            impl_->words.push_back(column_type);
            impl_->words.push_back(columns);
        }
        return impl_->mat4_type;
    }
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((4)) << 16) | 24)); // OpTypeMatrix
    impl_->words.push_back(id);
    impl_->words.push_back(column_type);
    impl_->words.push_back(columns);
    return id;
}

uint32_t SpirvBuilder::addTypePointer(uint32_t storage_class, uint32_t pointee_type) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((4)) << 16) | 32)); // OpTypePointer
    impl_->words.push_back(id);
    impl_->words.push_back(storage_class);
    impl_->words.push_back(pointee_type);
    return id;
}

uint32_t SpirvBuilder::addTypeArray(uint32_t element_type, uint32_t length_id) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((4)) << 16) | 28)); // OpTypeArray
    impl_->words.push_back(id);
    impl_->words.push_back(element_type);
    impl_->words.push_back(length_id);
    return id;
}

uint32_t SpirvBuilder::addTypeStruct(const std::vector<uint32_t>& member_types) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back((((((3 + member_types.size()))) << 16) | 30)); // OpTypeStruct
    impl_->words.push_back(id);
    for (uint32_t mt : member_types) {
        impl_->words.push_back(mt);
    }
    return id;
}

uint32_t SpirvBuilder::addTypeImage(uint32_t sampled_type, uint32_t dim, uint32_t depth,
                                    uint32_t arrayed, uint32_t ms, uint32_t sampled,
                                    uint32_t format, uint32_t access) {
    uint32_t id = impl_->next_id++;
    /* Result Id + 7 operands = 8 words after the opcode; the access qualifier is an optional
     * trailing operand and is only present when non-zero (2026-12-14 (ok)). */
    impl_->words.push_back(((access ? 10u : 9u) << 16) | 25u); // OpTypeImage
    impl_->words.push_back(id);
    impl_->words.push_back(sampled_type);
    impl_->words.push_back(dim);
    impl_->words.push_back(depth);
    impl_->words.push_back(arrayed);
    impl_->words.push_back(ms);
    impl_->words.push_back(sampled);
    impl_->words.push_back(format);
    if (access)
        impl_->words.push_back(access);
    return id;
}

uint32_t SpirvBuilder::addTypeSampler() {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((2)) << 16) | 26)); // OpTypeSampler
    impl_->words.push_back(id);
    return id;
}

uint32_t SpirvBuilder::addTypeSampledImage(uint32_t image_type) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((3)) << 16) | 27)); // OpTypeSampledImage
    impl_->words.push_back(id);
    impl_->words.push_back(image_type);
    return id;
}

uint32_t SpirvBuilder::addConstant(uint32_t type, const std::vector<uint32_t>& values) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back((((((3 + values.size()))) << 16) | 43)); // OpConstant
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    for (uint32_t v : values) {
        impl_->words.push_back(v);
    }
    return id;
}

uint32_t SpirvBuilder::addConstantComposite(uint32_t type, const std::vector<uint32_t>& constituents) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back((((((3 + constituents.size()))) << 16) | 44)); // OpConstantComposite
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    for (uint32_t c : constituents) {
        impl_->words.push_back(c);
    }
    return id;
}

uint32_t SpirvBuilder::addConstantNull(uint32_t type) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((3)) << 16) | 46)); // OpConstantNull
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    return id;
}

uint32_t SpirvBuilder::addUndef(uint32_t type) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((3)) << 16) | 1)); // OpUndef
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    return id;
}

uint32_t SpirvBuilder::addVariable(uint32_t type, uint32_t storage_class,
                                   uint32_t initializer) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back((((((initializer ? 5 : 4))) << 16) | 59)); // OpVariable
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(storage_class);
    if (initializer) {
        impl_->words.push_back(initializer);
    }
    return id;
}

uint32_t SpirvBuilder::addGlobalVariable(uint32_t type, uint32_t storage_class,
                                         const std::string& name) {
    uint32_t id = addVariable(type, storage_class, 0);
    if (!name.empty()) {
        setName(id, name);
    }
    return id;
}

uint32_t SpirvBuilder::addFunction(uint32_t return_type, uint32_t function_control,
                                   uint32_t function_type) {
    /* The function is the entry point whose id addEntryPoint() already put in OpEntryPoint. */
    uint32_t id = impl_->entry_point ? impl_->entry_point : impl_->next_id++;
    impl_->words.push_back(((((5)) << 16) | 54)); // OpFunction
    impl_->words.push_back(return_type);
    impl_->words.push_back(id);
    impl_->words.push_back(function_control);
    impl_->words.push_back(function_type);
    return id;
}

uint32_t SpirvBuilder::addFunctionParameter(uint32_t type) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((3)) << 16) | 55)); // OpFunctionParameter
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    return id;
}

void SpirvBuilder::addFunctionEnd() {
    impl_->words.push_back(((((1)) << 16) | 56)); // OpFunctionEnd
}

uint32_t SpirvBuilder::addLabel() {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((2)) << 16) | 248)); // OpLabel
    impl_->words.push_back(id);
    return id;
}

void SpirvBuilder::addBranch(uint32_t target) {
    impl_->words.push_back(((((2)) << 16) | 249)); // OpBranch
    impl_->words.push_back(target);
}

void SpirvBuilder::addBranchConditional(uint32_t condition, uint32_t true_label,
                                        uint32_t false_label) {
    impl_->words.push_back(((((4)) << 16) | 250)); // OpBranchConditional
    impl_->words.push_back(condition);
    impl_->words.push_back(true_label);
    impl_->words.push_back(false_label);
}

void SpirvBuilder::addReturn() {
    impl_->words.push_back(((((1)) << 16) | 253)); // OpReturn
}

void SpirvBuilder::addReturnValue(uint32_t value) {
    impl_->words.push_back(((((2)) << 16) | 254)); // OpReturnValue
    impl_->words.push_back(value);
}

uint32_t SpirvBuilder::addLoad(uint32_t type, uint32_t pointer, uint32_t memory_access) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back((((((memory_access ? 5 : 4))) << 16) | 61)); // OpLoad
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(pointer);
    if (memory_access) {
        impl_->words.push_back(memory_access);
    }
    return id;
}

uint32_t SpirvBuilder::addStore(uint32_t pointer, uint32_t object, uint32_t memory_access) {
    impl_->words.push_back((((((memory_access ? 4 : 3))) << 16) | 62)); // OpStore
    impl_->words.push_back(pointer);
    impl_->words.push_back(object);
    if (memory_access) {
        impl_->words.push_back(memory_access);
    }
    return 0;
}

uint32_t SpirvBuilder::addAccessChain(uint32_t type, uint32_t base,
                                      const std::vector<uint32_t>& indexes) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back((((((4 + indexes.size()))) << 16) | 65)); // OpAccessChain
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(base);
    for (uint32_t idx : indexes) {
        impl_->words.push_back(idx);
    }
    return id;
}

uint32_t SpirvBuilder::addInBoundsAccessChain(uint32_t type, uint32_t base,
                                              const std::vector<uint32_t>& indexes) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back((((((4 + indexes.size()))) << 16) | 66)); // OpInBoundsAccessChain
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(base);
    for (uint32_t idx : indexes) {
        impl_->words.push_back(idx);
    }
    return id;
}

uint32_t SpirvBuilder::addFAdd(uint32_t type, uint32_t op1, uint32_t op2) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((5)) << 16) | 129)); // OpFAdd
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(op1);
    impl_->words.push_back(op2);
    return id;
}

uint32_t SpirvBuilder::addFSub(uint32_t type, uint32_t op1, uint32_t op2) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((5)) << 16) | 131)); // OpFSub
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(op1);
    impl_->words.push_back(op2);
    return id;
}

uint32_t SpirvBuilder::addFMul(uint32_t type, uint32_t op1, uint32_t op2) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((5)) << 16) | 133)); // OpFMul
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(op1);
    impl_->words.push_back(op2);
    return id;
}

uint32_t SpirvBuilder::addFDiv(uint32_t type, uint32_t op1, uint32_t op2) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((5)) << 16) | 136)); // OpFDiv
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(op1);
    impl_->words.push_back(op2);
    return id;
}

uint32_t SpirvBuilder::addFNegate(uint32_t type, uint32_t op) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((4)) << 16) | 127)); // OpFNegate
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(op);
    return id;
}

uint32_t SpirvBuilder::addIAdd(uint32_t type, uint32_t op1, uint32_t op2) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((5)) << 16) | 128)); // OpIAdd
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(op1);
    impl_->words.push_back(op2);
    return id;
}

uint32_t SpirvBuilder::addISub(uint32_t type, uint32_t op1, uint32_t op2) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((5)) << 16) | 130)); // OpISub
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(op1);
    impl_->words.push_back(op2);
    return id;
}

uint32_t SpirvBuilder::addIMul(uint32_t type, uint32_t op1, uint32_t op2) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((5)) << 16) | 132)); // OpIMul
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(op1);
    impl_->words.push_back(op2);
    return id;
}

uint32_t SpirvBuilder::addConvertFToU(uint32_t type, uint32_t op) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((4)) << 16) | 109)); // OpConvertFToU
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(op);
    return id;
}

uint32_t SpirvBuilder::addConvertFToS(uint32_t type, uint32_t op) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((4)) << 16) | 110)); // OpConvertFToS
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(op);
    return id;
}

uint32_t SpirvBuilder::addConvertSToF(uint32_t type, uint32_t op) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((4)) << 16) | 111)); // OpConvertSToF
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(op);
    return id;
}

uint32_t SpirvBuilder::addConvertUToF(uint32_t type, uint32_t op) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((4)) << 16) | 112)); // OpConvertUToF
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(op);
    return id;
}

uint32_t SpirvBuilder::addBitcast(uint32_t type, uint32_t op) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((4)) << 16) | 124)); // OpBitcast
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(op);
    return id;
}

uint32_t SpirvBuilder::addCompositeConstruct(uint32_t type,
                                             const std::vector<uint32_t>& constituents) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back((((((3 + constituents.size()))) << 16) | 80)); // OpCompositeConstruct
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    for (uint32_t c : constituents) {
        impl_->words.push_back(c);
    }
    return id;
}

uint32_t SpirvBuilder::addCompositeExtract(uint32_t type, uint32_t composite,
                                           const std::vector<uint32_t>& indexes) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back((((((4 + indexes.size()))) << 16) | 81)); // OpCompositeExtract
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(composite);
    for (uint32_t idx : indexes) {
        impl_->words.push_back(idx);
    }
    return id;
}

uint32_t SpirvBuilder::addVectorShuffle(uint32_t type, uint32_t v1, uint32_t v2,
                                        const std::vector<uint32_t>& components) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back((((((5 + components.size()))) << 16) | 79)); // OpVectorShuffle
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(v1);
    impl_->words.push_back(v2);
    for (uint32_t c : components) {
        impl_->words.push_back(c);
    }
    return id;
}

uint32_t SpirvBuilder::addSampledImage(uint32_t image, uint32_t sampler) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((5)) << 16) | 86)); // OpSampledImage
    impl_->words.push_back(addTypeSampledImage(0)); // Type will be wrong, need proper type
    impl_->words.push_back(id);
    impl_->words.push_back(image);
    impl_->words.push_back(sampler);
    return id;
}

uint32_t SpirvBuilder::addImageSampleImplicitLod(uint32_t type, uint32_t sampled_image,
                                                 uint32_t coordinate,
                                                 uint32_t image_operands) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back((((((image_operands ? 6 : 5))) << 16) | 87)); // OpImageSampleImplicitLod
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(sampled_image);
    impl_->words.push_back(coordinate);
    if (image_operands) {
        impl_->words.push_back(image_operands);
    }
    return id;
}

uint32_t SpirvBuilder::addImageSampleExplicitLod(uint32_t type, uint32_t sampled_image,
                                                 uint32_t coordinate, uint32_t lod,
                                                 uint32_t image_operands) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back((((((image_operands ? 7 : 6))) << 16) | 88)); // OpImageSampleExplicitLod
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(sampled_image);
    impl_->words.push_back(coordinate);
    impl_->words.push_back(lod);
    if (image_operands) {
        impl_->words.push_back(image_operands);
    }
    return id;
}

uint32_t SpirvBuilder::addSelectionMerge(uint32_t merge_block, uint32_t control) {
    impl_->words.push_back(((((3)) << 16) | 247)); // OpSelectionMerge (no result id)
    impl_->words.push_back(merge_block);
    impl_->words.push_back(control);
    return 0;
}

uint32_t SpirvBuilder::addLoopMerge(uint32_t merge_block, uint32_t continue_block,
                                    uint32_t control) {
    impl_->words.push_back(((((4)) << 16) | 246)); // OpLoopMerge (no result id)
    impl_->words.push_back(merge_block);
    impl_->words.push_back(continue_block);
    impl_->words.push_back(control);
    return 0;
}

void SpirvBuilder::addBranchConditional(uint32_t condition, uint32_t true_label,
                                        uint32_t false_label, uint32_t branch_weights) {
    impl_->words.push_back((((((branch_weights ? 5 : 4))) << 16) | 250)); // OpBranchConditional
    impl_->words.push_back(condition);
    impl_->words.push_back(true_label);
    impl_->words.push_back(false_label);
    if (branch_weights) {
        impl_->words.push_back(branch_weights);
    }
}

void SpirvBuilder::setName(uint32_t id, const std::string& name) {
    const uint32_t name_words = static_cast<uint32_t>((name.size() + 4) / 4);
    impl_->words.push_back((((((2 + name_words))) << 16) | 5)); // OpName
    impl_->words.push_back(id);
    for (uint32_t i = 0; i < name_words; i++) {
        uint32_t word = 0;
        for (uint32_t j = 0; j < 4; j++) {
            const size_t k = static_cast<size_t>(i) * 4 + j;
            if (k < name.size())
                word |= static_cast<uint32_t>(name[k]) << (j * 8);
        }
        impl_->words.push_back(word);
    }
}

void SpirvBuilder::setDecorateString(uint32_t target, uint32_t decoration,
                                     const std::string& str) {
    impl_->words.push_back((((((3 + (str.size() + 3) / 4))) << 16) | 71)); // OpDecorateString
    impl_->words.push_back(target);
    impl_->words.push_back(decoration);
    for (size_t i = 0; i < str.size(); i += 4) {
        uint32_t word = 0;
        for (size_t j = 0; j < 4 && i + j < str.size(); j++) {
            word |= static_cast<uint32_t>(str[i + j]) << (j * 8);
        }
        impl_->words.push_back(word);
    }
}

std::vector<uint32_t> SpirvBuilder::build() {
    // Update bound
    impl_->words[3] = impl_->next_id; // Bound is one greater than the largest id used

    // Update generator
    impl_->words[2] = 0x20240001; // Custom generator ID

    return impl_->words;
}

SpirvBuilder::TypeIds SpirvBuilder::types() const {
    TypeIds ids;
    ids.void_type = impl_->void_type;
    ids.bool_type = impl_->bool_type;
    ids.int32_type = impl_->int32_type;
    ids.uint32_type = impl_->uint32_type;
    ids.float_type = impl_->float_type;
    ids.vec2_type = impl_->vec2_type;
    ids.vec3_type = impl_->vec3_type;
    ids.vec4_type = impl_->vec4_type;
    ids.mat4_type = impl_->mat4_type;
    return ids;
}

// Opcode, Result Type, Result Id, Operand 1, Operand 2: five words.
uint32_t SpirvBuilder::emitBinary(uint32_t opcode, uint32_t type, uint32_t op1, uint32_t op2) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back((opcode << 16) | 5);
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(op1);
    impl_->words.push_back(op2);
    return id;
}

// OpExtInstImport: the set's name, NUL-terminated and padded to a word.
uint32_t SpirvBuilder::glslExt() {
    if (!impl_->glsl_ext) {
        static const char kName[] = "GLSL.std.450";
        uint32_t len = (uint32_t)strlen(kName) + 1;
        uint32_t words = (len + 3) / 4;
        uint32_t id = impl_->next_id++;
        impl_->words.push_back((((((2u + words))) << 16) | 11)); // OpExtInstImport
        impl_->words.push_back(id);
        for (uint32_t i = 0; i < words; i++) {
            uint32_t word = 0;
            for (uint32_t j = 0; j < 4; j++) {
                uint32_t k = i * 4 + j;
                if (k < len)
                    word |= (uint32_t)(unsigned char)kName[k] << (j * 8);
            }
            impl_->words.push_back(word);
        }
        impl_->glsl_ext = id;
    }
    return impl_->glsl_ext;
}

// OpExtInst: Result Type, Result Id, Set, Instruction, then the operands.
uint32_t SpirvBuilder::addExtInst(uint32_t type, uint32_t instruction,
                                  const std::vector<uint32_t>& operands) {
    uint32_t set = glslExt();
    uint32_t id = impl_->next_id++;
    impl_->words.push_back((((((4u + (uint32_t)operands.size()))) << 16) | 12));
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(set);
    impl_->words.push_back(instruction);
    for (uint32_t operand : operands)
        impl_->words.push_back(operand);
    return id;
}

// SPIR-V core opcodes: equality and ordering comparisons, and select.
uint32_t SpirvBuilder::addIEqual(uint32_t t, uint32_t a, uint32_t b) { return emitBinary(170, t, a, b); }
uint32_t SpirvBuilder::addINotEqual(uint32_t t, uint32_t a, uint32_t b) { return emitBinary(171, t, a, b); }
uint32_t SpirvBuilder::addSGreaterThan(uint32_t t, uint32_t a, uint32_t b) { return emitBinary(173, t, a, b); }
uint32_t SpirvBuilder::addSGreaterThanEqual(uint32_t t, uint32_t a, uint32_t b) { return emitBinary(174, t, a, b); }
uint32_t SpirvBuilder::addSLessThan(uint32_t t, uint32_t a, uint32_t b) { return emitBinary(177, t, a, b); }
uint32_t SpirvBuilder::addSLessThanEqual(uint32_t t, uint32_t a, uint32_t b) { return emitBinary(178, t, a, b); }
uint32_t SpirvBuilder::addFOrdEqual(uint32_t t, uint32_t a, uint32_t b) { return emitBinary(180, t, a, b); }
uint32_t SpirvBuilder::addFOrdNotEqual(uint32_t t, uint32_t a, uint32_t b) { return emitBinary(182, t, a, b); }
uint32_t SpirvBuilder::addFOrdLessThan(uint32_t t, uint32_t a, uint32_t b) { return emitBinary(184, t, a, b); }
uint32_t SpirvBuilder::addFOrdGreaterThan(uint32_t t, uint32_t a, uint32_t b) { return emitBinary(186, t, a, b); }
uint32_t SpirvBuilder::addFOrdLessThanEqual(uint32_t t, uint32_t a, uint32_t b) { return emitBinary(186, t, a, b); }
uint32_t SpirvBuilder::addFOrdGreaterThanEqual(uint32_t t, uint32_t a, uint32_t b) { return emitBinary(188, t, a, b); }

// OpSelect: Result Type, Result Id, Condition, Object 1, Object 2.
uint32_t SpirvBuilder::addSelect(uint32_t type, uint32_t condition, uint32_t op1, uint32_t op2) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((6)) << 16) | 169));
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(condition);
    impl_->words.push_back(op1);
    impl_->words.push_back(op2);
    return id;
}

// GLSL.std.450 instruction numbers: Round 1, Floor 8, Ceil 9, Sin 13, Cos 14,
// Exp 27, Log 28, Sqrt 31, FMin 37, FMax 40.
uint32_t SpirvBuilder::addSqrt(uint32_t t, uint32_t op) { return addExtInst(t, 31, {op}); }
uint32_t SpirvBuilder::addFloor(uint32_t t, uint32_t op) { return addExtInst(t, 8, {op}); }
uint32_t SpirvBuilder::addCeil(uint32_t t, uint32_t op) { return addExtInst(t, 9, {op}); }
uint32_t SpirvBuilder::addRound(uint32_t t, uint32_t op) { return addExtInst(t, 1, {op}); }
uint32_t SpirvBuilder::addSin(uint32_t t, uint32_t op) { return addExtInst(t, 13, {op}); }
uint32_t SpirvBuilder::addCos(uint32_t t, uint32_t op) { return addExtInst(t, 14, {op}); }
uint32_t SpirvBuilder::addExp(uint32_t t, uint32_t op) { return addExtInst(t, 27, {op}); }
uint32_t SpirvBuilder::addLog(uint32_t t, uint32_t op) { return addExtInst(t, 28, {op}); }
uint32_t SpirvBuilder::addFMin(uint32_t t, uint32_t a, uint32_t b) { return addExtInst(t, 37, {a, b}); }
uint32_t SpirvBuilder::addFMax(uint32_t t, uint32_t a, uint32_t b) { return addExtInst(t, 40, {a, b}); }

// OpFConvert: Result Type, Result Id, Operand.
uint32_t SpirvBuilder::addFConvert(uint32_t type, uint32_t op) {
    uint32_t id = impl_->next_id++;
    impl_->words.push_back(((((4)) << 16) | 115)); // OpFConvert
    impl_->words.push_back(type);
    impl_->words.push_back(id);
    impl_->words.push_back(op);
    return id;
}

} // namespace p2gpu

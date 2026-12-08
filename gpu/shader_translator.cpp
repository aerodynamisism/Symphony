/* GCN to SPIR-V shader translator implementation */
#include "shader_translator.hpp"
#include "gcn_decode.hpp"
#include <cstdio>
#include <cstring>

namespace p2gpu {

ShaderTranslator::ShaderTranslator() = default;

std::vector<uint32_t> ShaderTranslator::translate(const DecodedShader& shader, ShaderStage stage) {
    std::vector<uint32_t> spirv;
    last_error_.clear();

    if (!translateShader(shader, stage, spirv)) {
        return {};
    }

    return spirv;
}

bool ShaderTranslator::translateShader(const DecodedShader& shader, ShaderStage stage,
                                       std::vector<uint32_t>& spirv_out) {
    SpirvBuilder builder(stage == ShaderStage::VS ? SpirvTarget::Vertex :
                         stage == ShaderStage::PS ? SpirvTarget::Fragment :
                         SpirvTarget::Compute);

    TranslationContext ctx;
    ctx.shader = &shader;
    ctx.builder = &builder;
    ctx.target = (stage == ShaderStage::VS) ? SpirvTarget::Vertex
               : (stage == ShaderStage::PS) ? SpirvTarget::Fragment
                                            : SpirvTarget::Compute;

    // Setup basic types
    uint32_t void_type = builder.addTypeVoid();
    builder.addTypeBool();
    builder.addTypeInt(32, 1);
    builder.addTypeInt(32, 0);
    uint32_t float_type = builder.addTypeFloat(32);
    builder.addTypeVector(float_type, 2);
    builder.addTypeVector(float_type, 3);
    uint32_t vec4_type = builder.addTypeVector(float_type, 4);
    builder.addTypeMatrix(vec4_type, 4);

    // Memory model
    builder.addMemoryModel(0, 0); // Logical, GLSL450

    // Entry point
    std::string entry_name = (stage == ShaderStage::VS) ? "main_vs" : "main_ps";
    uint32_t func_type = builder.addFunction(void_type, 0, 0); // No return, no params
    uint32_t entry_point = builder.addEntryPoint(
        stage == ShaderStage::VS ? 0 : 1, // Vertex=0, Fragment=1
        entry_name,
        {} // Interfaces - will be filled by setupShaderInterface
    );

    // Execution modes
    if (stage == ShaderStage::VS) {
        builder.addExecutionMode(entry_point, 4, 0); // OriginUpperLeft
    }

    // Setup shader interface (inputs/outputs/uniforms)
    setupShaderInterface(ctx, stage);

    // Build function
    builder.addFunction(void_type, 0, func_type);
    ctx.current_block = builder.addLabel();

    // Translate instructions
    translateInstructions(ctx);

    // Finalize
    builder.addReturn();
    builder.addFunctionEnd();

    // Build SPIR-V
    spirv_out = builder.build();
    return true;
}

void ShaderTranslator::setupShaderInterface(TranslationContext& ctx, ShaderStage stage) {
    SpirvBuilder& builder = *ctx.builder;

    // Input/output variables
    if (stage == ShaderStage::VS) {
        // Vertex shader inputs (attributes)
        // Location 0: position (vec4)
        uint32_t pos_type = builder.addTypeVector(ctx.builder->types().float_type, 4);
        uint32_t pos_ptr = builder.addTypePointer(0, pos_type); // Input storage class
        uint32_t pos_var = builder.addVariable(pos_ptr, 0);
        builder.addDecorations(pos_var, 30, 0); // Location 0

        // Location 1: color (vec4)
        uint32_t col_var = builder.addVariable(pos_ptr, 0);
        builder.addDecorations(col_var, 30, 1);

        // Vertex shader outputs
        uint32_t out_pos_type = builder.addTypeVector(ctx.builder->types().float_type, 4);
        uint32_t out_pos_ptr = builder.addTypePointer(15, out_pos_type); // Output storage class
        uint32_t out_pos_var = builder.addVariable(out_pos_ptr, 15);
        builder.addDecorations(out_pos_var, 30, 0); // Position output
        builder.addDecorations(out_pos_var, 35, 0); // BuiltIn Position

        ctx.position_output = out_pos_var;
    } else if (stage == ShaderStage::PS) {
        // Fragment shader inputs (interpolated from VS)
        uint32_t vec4_type = builder.addTypeVector(ctx.builder->types().float_type, 4);
        uint32_t vec4_ptr = builder.addTypePointer(15, vec4_type);
        uint32_t color_in = builder.addVariable(vec4_ptr, 15);
        builder.addDecorations(color_in, 30, 0); // Location 0
        builder.addDecorations(color_in, 33, 0); // Smooth interpolation

        // Fragment shader output
        uint32_t out_color_type = builder.addTypeVector(ctx.builder->types().float_type, 4);
        uint32_t out_color_ptr = builder.addTypePointer(15, out_color_type);
        uint32_t out_color_var = builder.addVariable(out_color_ptr, 15);
        builder.addDecorations(out_color_var, 30, 0); // Location 0
        ctx.color_output = out_color_var;
    }

    // Uniform buffer (constant buffer)
    // Layout: std140
    uint32_t float_type = ctx.builder->types().float_type;
    uint32_t vec4_type = builder.addTypeVector(float_type, 4);
    uint32_t mat4_type = builder.addTypeMatrix(vec4_type, 4);

    // Constant buffer struct
    std::vector<uint32_t> cb_members;
    cb_members.push_back(mat4_type); // view_proj matrix
    // Add more as needed
    uint32_t cb_struct = builder.addTypeStruct(cb_members);
    builder.addDecorations(cb_struct, 4); // Block

    // Member decorations
    builder.addMemberDecorate(cb_struct, 0, 30, 0); // Offset 0

    // Uniform buffer variable
    uint32_t cb_ptr = builder.addTypePointer(0, cb_struct);
    uint32_t cb_var = builder.addVariable(cb_ptr, 0);
    builder.addDecorations(cb_var, 30, 0); // Binding 0
    builder.addDecorations(cb_var, 31, 0); // Descriptor set 0

    ctx.constant_buffer_ptr = cb_var;
}

void ShaderTranslator::translateInstructions(TranslationContext& ctx) {
    const DecodedShader& shader = *ctx.shader;

    for (const auto& inst : shader.instructions) {
        switch (inst.encoding) {
            case GcnEncoding::SOP1:
                translateSOP1(ctx, inst);
                break;
            case GcnEncoding::SOPP:
                translateSOPP(ctx, inst);
                break;
            case GcnEncoding::SOPC:
                translateSOPC(ctx, inst);
                break;
            case GcnEncoding::VOP1:
                translateVOP1(ctx, inst);
                break;
            case GcnEncoding::VOPC:
                translateVOPC(ctx, inst);
                break;
            case GcnEncoding::VOP2:
                translateVOP2(ctx, inst);
                break;
            case GcnEncoding::VOP3:
                translateVOP3(ctx, inst);
                break;
            case GcnEncoding::SMRD:
                translateSMRD(ctx, inst);
                break;
            case GcnEncoding::SOPK:
                translateSOPK(ctx, inst);
                break;
            case GcnEncoding::SOP2:
                translateSOP2(ctx, inst);
                break;
            case GcnEncoding::MIMG:
                translateMIMG(ctx, inst);
                break;
            case GcnEncoding::MUBUF:
                translateMUBUF(ctx, inst);
                break;
            case GcnEncoding::MTBUF:
                translateMTBUF(ctx, inst);
                break;
            case GcnEncoding::EXP:
                translateEXP(ctx, inst);
                break;
            case GcnEncoding::VINTRP:
                translateVINTRP(ctx, inst);
                break;
            case GcnEncoding::BRANCH:
                translateBRANCH(ctx, inst);
                break;
            default:
                break;
        }
    }
}

void ShaderTranslator::translateSOP1(TranslationContext& ctx, const GcnInstruction& inst) {
    // Scalar ALU operations
    uint32_t src0 = getSgpr(ctx, inst.ssrc0);

    switch (inst.opcode) {
        case 0: // s_mov_b32
            setSgpr(ctx, inst.sdst, src0);
            break;
        case 1: // s_mov_b64
            // 64-bit move - need two registers
            setSgpr(ctx, inst.sdst, src0);
            setSgpr(ctx, inst.sdst + 1, getSgpr(ctx, inst.ssrc0 + 1));
            break;
        // ... more SOP1 ops
        default:
            break;
    }
}

void ShaderTranslator::translateSOPP(TranslationContext& ctx, const GcnInstruction& inst) {
    // Scalar control flow
    SpirvBuilder& b = *ctx.builder;

    switch (inst.opcode) {
        case 1: // s_endpgm
            b.addReturn();
            break;
        case 2: // s_waitcnt
            // Memory barrier
            b.addStore(0, 0, 0x1); // Acquire/Release
            break;
        default:
            break;
    }
}

void ShaderTranslator::translateSOPC(TranslationContext& ctx, const GcnInstruction& inst) {
    // Scalar comparison
    uint32_t src0 = getSgpr(ctx, inst.ssrc0);
    uint32_t src1 = getSgpr(ctx, inst.ssrc1);
    uint32_t result = 0;

    SpirvBuilder& b = *ctx.builder;
    uint32_t bool_type = b.types().bool_type;

    switch (inst.opcode) {
        case 0: // s_cmp_eq_i32
            result = b.addIEqual(bool_type, src0, src1);
            break;
        case 1: // s_cmp_lg_i32
            result = b.addINotEqual(bool_type, src0, src1);
            break;
        case 2: // s_cmp_gt_i32
            result = b.addSGreaterThan(bool_type, src0, src1);
            break;
        case 3: // s_cmp_ge_i32
            result = b.addSGreaterThanEqual(bool_type, src0, src1);
            break;
        case 4: // s_cmp_lt_i32
            result = b.addSLessThan(bool_type, src0, src1);
            break;
        case 5: // s_cmp_le_i32
            result = b.addSLessThanEqual(bool_type, src0, src1);
            break;
        default:
            break;
    }

    setVcc(ctx, result);
}

void ShaderTranslator::translateVOP1(TranslationContext& ctx, const GcnInstruction& inst) {
    // Vector ALU single operand
    uint32_t src = getVgpr(ctx, inst.vsrc0);

    SpirvBuilder& b = *ctx.builder;
    uint32_t float_type = b.types().float_type;
    uint32_t int_type = b.types().int32_type;

    switch (inst.opcode) {
        case 1: // v_mov_b32
            setVgpr(ctx, inst.vdst, src);
            break;
        case 2: // v_readfirstlane_b32
            // Read first active lane
            setVgpr(ctx, inst.vdst, b.addCompositeExtract(int_type, src, {0}));
            break;
        case 3: // v_readlane_b32
            // Read specific lane
            break;
        case 4: // v_writelane_b32
            // Write specific lane
            break;
        case 6: // v_cvt_i32_f32
            setVgpr(ctx, inst.vdst, b.addConvertFToS(int_type, src));
            break;
        case 7: // v_cvt_f32_i32
            setVgpr(ctx, inst.vdst, b.addConvertSToF(float_type, src));
            break;
        case 8: // v_cvt_f32_u32
            setVgpr(ctx, inst.vdst, b.addConvertUToF(float_type, src));
            break;
        case 9: // v_cvt_u32_f32
            setVgpr(ctx, inst.vdst, b.addConvertFToU(b.types().uint32_type, src));
            break;
        case 22: // v_fract_f32
            setVgpr(ctx, inst.vdst, b.addFSub(float_type, src, b.addFloor(float_type, src)));
            break;
        case 23: // v_trunc_f32
            setVgpr(ctx, inst.vdst, b.addFConvert(float_type, b.addConvertFToS(int_type, src)));
            break;
        case 24: // v_ceil_f32
            setVgpr(ctx, inst.vdst, b.addCeil(float_type, src));
            break;
        case 25: // v_rndne_f32
            setVgpr(ctx, inst.vdst, b.addRound(float_type, src));
            break;
        case 26: // v_floor_f32
            setVgpr(ctx, inst.vdst, b.addFloor(float_type, src));
            break;
        case 27: // v_exp_f32
            setVgpr(ctx, inst.vdst, b.addExp(float_type, src));
            break;
        case 28: // v_log_f32
            setVgpr(ctx, inst.vdst, b.addLog(float_type, src));
            break;
        case 29: // v_sin_f32
            setVgpr(ctx, inst.vdst, b.addSin(float_type, src));
            break;
        case 30: // v_cos_f32
            setVgpr(ctx, inst.vdst, b.addCos(float_type, src));
            break;
        case 31: // v_sqrt_f32
            setVgpr(ctx, inst.vdst, b.addSqrt(float_type, src));
            break;
        case 32: // v_rsq_f32
            setVgpr(ctx, inst.vdst, b.addFDiv(float_type, b.addConstant(float_type, {0x3F800000}), b.addSqrt(float_type, src)));
            break;
        case 33: // v_rcp_f32
            setVgpr(ctx, inst.vdst, b.addFDiv(float_type, b.addConstant(float_type, {0x3F800000}), src));
            break;
        case 50: // v_cvt_pknorm_i16_f32
        case 51: // v_cvt_pknorm_u16_f32
        case 52: // v_cvt_pkrtz_f16_f32
            // Packing instructions - simplified
            break;
        default:
            break;
    }
}

void ShaderTranslator::translateVOPC(TranslationContext& ctx, const GcnInstruction& inst) {
    // Vector comparison
    uint32_t src0 = getVgpr(ctx, inst.vsrc0);
    uint32_t src1 = getVgpr(ctx, inst.vsrc1);
    uint32_t result = 0;

    SpirvBuilder& b = *ctx.builder;
    uint32_t bool_type = b.types().bool_type;

    switch (inst.opcode) {
        case 0: // v_cmp_f
        case 1: // v_cmp_lt_f32
            result = b.addFOrdLessThan(bool_type, src0, src1);
            break;
        case 2: // v_cmp_eq_f32
            result = b.addFOrdEqual(bool_type, src0, src1);
            break;
        case 3: // v_cmp_le_f32
            result = b.addFOrdLessThanEqual(bool_type, src0, src1);
            break;
        case 4: // v_cmp_gt_f32
            result = b.addFOrdGreaterThan(bool_type, src0, src1);
            break;
        case 5: // v_cmp_ge_f32
            result = b.addFOrdGreaterThanEqual(bool_type, src0, src1);
            break;
        case 6: // v_cmp_lg_f32
            result = b.addFOrdNotEqual(bool_type, src0, src1);
            break;
        case 7: // v_cmp_tru_f32
            result = b.addConstant(bool_type, {1});
            break;
        default:
            break;
    }

    setVcc(ctx, result);
}

void ShaderTranslator::translateVOP2(TranslationContext& ctx, const GcnInstruction& inst) {
    // Vector ALU two operands
    uint32_t src0 = getVgpr(ctx, inst.vsrc0);
    uint32_t src1 = getVgpr(ctx, inst.vsrc1);

    SpirvBuilder& b = *ctx.builder;
    uint32_t float_type = b.types().float_type;
    uint32_t int_type = b.types().int32_type;
    uint32_t uint_type = b.types().uint32_type;

    switch (inst.opcode) {
        case 0: // v_add_f32
            setVgpr(ctx, inst.vdst, b.addFAdd(float_type, src0, src1));
            break;
        case 1: // v_sub_f32
            setVgpr(ctx, inst.vdst, b.addFSub(float_type, src0, src1));
            break;
        case 2: // v_subrev_f32
            setVgpr(ctx, inst.vdst, b.addFSub(float_type, src1, src0));
            break;
        case 3: // v_mac_f32
            // Multiply-accumulate: dst = src0 * src1 + dst_prev
            {
                uint32_t mul = b.addFMul(float_type, src0, src1);
                uint32_t prev = getVgpr(ctx, inst.vdst);
                setVgpr(ctx, inst.vdst, b.addFAdd(float_type, mul, prev));
            }
            break;
        case 4: // v_mul_f32
            setVgpr(ctx, inst.vdst, b.addFMul(float_type, src0, src1));
            break;
        case 5: // v_mul_i32_i24
        case 6: // v_mul_hi_i32_i24
        case 7: // v_mul_u32_u24
        case 8: // v_mul_hi_u32_u24
            // Integer multiply
            break;
        case 9: // v_min_f32
            setVgpr(ctx, inst.vdst, b.addFMin(float_type, src0, src1));
            break;
        case 10: // v_max_f32
            setVgpr(ctx, inst.vdst, b.addFMax(float_type, src0, src1));
            break;
        case 15: // v_cndmask_b32
            // Conditional mask: dst = vcc ? src0 : src1
            {
                uint32_t vcc = getVcc(ctx);
                setVgpr(ctx, inst.vdst, b.addSelect(uint_type, vcc, src0, src1));
            }
            break;
        case 16: // v_add_u32
            setVgpr(ctx, inst.vdst, b.addIAdd(uint_type, src0, src1));
            break;
        case 17: // v_sub_u32
            setVgpr(ctx, inst.vdst, b.addISub(uint_type, src0, src1));
            break;
        case 18: // v_subrev_u32
            setVgpr(ctx, inst.vdst, b.addISub(uint_type, src1, src0));
            break;
        case 19: // v_add_i32
            setVgpr(ctx, inst.vdst, b.addIAdd(int_type, src0, src1));
            break;
        case 20: // v_sub_i32
            setVgpr(ctx, inst.vdst, b.addISub(int_type, src0, src1));
            break;
        case 21: // v_subrev_i32
            setVgpr(ctx, inst.vdst, b.addISub(int_type, src1, src0));
            break;
        default:
            break;
    }
}

void ShaderTranslator::translateVOP3(TranslationContext& ctx, const GcnInstruction& inst) {
    // Extended vector ALU - handles modifiers (abs, neg, omod, clamp)
    // Simplified: delegate to VOP2 for now
    translateVOP2(ctx, inst);
}

void ShaderTranslator::translateSMRD(TranslationContext& ctx, const GcnInstruction& inst) {
    // Scalar memory read (buffer loads)
    // S_BUFFER_LOAD_DWORDX4 etc.
    uint32_t offset = inst.simm16 * 4; // Byte offset

    SpirvBuilder& b = *ctx.builder;

    switch (inst.opcode) {
        case 5: // s_buffer_load_dword
        case 6: // s_buffer_load_dwordx2
        case 7: // s_buffer_load_dwordx4
        case 8: // s_buffer_load_dwordx8
        case 9: // s_buffer_load_dwordx16
            // Load from constant buffer
            {
                uint32_t ptr = b.addInBoundsAccessChain(
                    b.types().int32_type, ctx.constant_buffer_ptr, {offset / 4});
                uint32_t val = b.addLoad(b.types().int32_type, ptr);
                setSgpr(ctx, inst.sdst, val);
                if (inst.opcode >= 6) {
                    // Load multiple dwords
                    for (int i = 1; i < (inst.opcode == 7 ? 4 : (inst.opcode == 8 ? 8 : 16)); i++) {
                        uint32_t ptr2 = b.addInBoundsAccessChain(
                            b.types().int32_type, ctx.constant_buffer_ptr, {offset / 4 + i});
                        uint32_t val2 = b.addLoad(b.types().int32_type, ptr2);
                        setSgpr(ctx, inst.sdst + i, val2);
                    }
                }
            }
            break;
        default:
            break;
    }
}

void ShaderTranslator::translateSOPK(TranslationContext& ctx, const GcnInstruction& inst) {
    // Scalar with immediate
    int32_t imm = inst.simm16_signed;

    SpirvBuilder& b = *ctx.builder;
    uint32_t int_type = b.types().int32_type;

    switch (inst.opcode) {
        case 0: // s_movk_i32
            setSgpr(ctx, inst.sdst, b.addConstant(int_type, {static_cast<uint32_t>(imm)}));
            break;
        case 7: // s_addk_i32
            setSgpr(ctx, inst.sdst, b.addIAdd(int_type, getSgpr(ctx, inst.sdst),
                                               b.addConstant(int_type, {static_cast<uint32_t>(imm)})));
            break;
        case 8: // s_mulk_i32
            setSgpr(ctx, inst.sdst, b.addIMul(int_type, getSgpr(ctx, inst.sdst),
                                               b.addConstant(int_type, {static_cast<uint32_t>(imm)})));
            break;
        default:
            break;
    }
}

void ShaderTranslator::translateSOP2(TranslationContext& ctx, const GcnInstruction& inst) {
    // Scalar two-operand
    translateSOP1(ctx, inst); // Similar handling
}

void ShaderTranslator::translateMIMG(TranslationContext& ctx, const GcnInstruction& inst) {
    // Image/sample operations
    // IMAGE_SAMPLE is the main one we care about
    if (inst.mimg_op >= 32 && inst.mimg_op <= 63) {
        // This is a sample operation
        uint32_t vaddr = getVgpr(ctx, inst.vaddr);
        uint32_t srsrc = getSgpr(ctx, inst.srsrc);
        uint32_t ssamp = getSgpr(ctx, inst.ssamp);

        // In a real implementation, this would:
        // 1. Create sampled image from resource + sampler
        // 2. Call OpImageSampleImplicitLod
        // 3. Write results to vdata registers

        SpirvBuilder& b = *ctx.builder;
        uint32_t vec4_type = b.types().vec4_type;

        // Placeholder: create a dummy sampled image and sample it
        uint32_t sampled_image = b.addSampledImage(srsrc, ssamp);
        uint32_t coord = vaddr; // Texture coordinates
        uint32_t result = b.addImageSampleImplicitLod(vec4_type, sampled_image, coord);

        // Write to vdata, vdata+1, vdata+2, vdata+3
        setVgpr(ctx, inst.vdata, b.addCompositeExtract(vec4_type, result, {0}));
        setVgpr(ctx, inst.vdata + 1, b.addCompositeExtract(vec4_type, result, {1}));
        setVgpr(ctx, inst.vdata + 2, b.addCompositeExtract(vec4_type, result, {2}));
        setVgpr(ctx, inst.vdata + 3, b.addCompositeExtract(vec4_type, result, {3}));
    }
}

void ShaderTranslator::translateMUBUF(TranslationContext&, const GcnInstruction&) {
    // Memory buffer operations
}

void ShaderTranslator::translateMTBUF(TranslationContext&, const GcnInstruction&) {
    // Typed buffer operations
}

void ShaderTranslator::translateEXP(TranslationContext& ctx, const GcnInstruction& inst) {
    // Export instructions - vertex outputs, pixel outputs
    SpirvBuilder& b = *ctx.builder;

    uint32_t src0 = (inst.exp_src0 != 0xF) ? getVgpr(ctx, inst.exp_src0) : 0;
    uint32_t src1 = (inst.exp_src1 != 0xF) ? getVgpr(ctx, inst.exp_src1) : 0;
    uint32_t src2 = (inst.exp_src2 != 0xF) ? getVgpr(ctx, inst.exp_src2) : 0;
    uint32_t src3 = (inst.exp_src3 != 0xF) ? getVgpr(ctx, inst.exp_src3) : 0;

    switch (inst.exp_target) {
        case 0: // Position (gl_Position)
            if (ctx.position_output) {
                // Build vec4 from sources
                uint32_t vec4_type = b.types().vec4_type;
                uint32_t pos = b.addCompositeConstruct(vec4_type, {src0, src1, src2, src3});
                b.addStore(ctx.position_output, pos);
            }
            break;
        case 8: // Color 0
        case 9: // Color 1
        case 10: // Color 2
        case 11: // Color 3
            if (ctx.color_output) {
                uint32_t vec4_type = b.types().vec4_type;
                uint32_t color = b.addCompositeConstruct(vec4_type, {src0, src1, src2, src3});
                b.addStore(ctx.color_output, color);
            }
            break;
        default:
            // Param exports
            break;
    }
}

void ShaderTranslator::translateVINTRP(TranslationContext& ctx, const GcnInstruction& inst) {
    // Vertex interpolation
    // V_INTERP_P1, V_INTERP_P2, V_INTERP_MOV
    uint32_t attr = getVgpr(ctx, inst.vsrc0);
    uint32_t interp = getSgpr(ctx, inst.ssrc0);

    SpirvBuilder& b = *ctx.builder;
    uint32_t float_type = b.types().float_type;

    switch (inst.opcode) {
        case 0: // V_INTERP_P1_F32
            // First interpolation step
            setVgpr(ctx, inst.vdst, b.addFAdd(float_type, attr, interp));
            break;
        case 1: // V_INTERP_P2_F32
            // Second interpolation step
            setVgpr(ctx, inst.vdst, b.addFAdd(float_type, getVgpr(ctx, inst.vdst), interp));
            break;
        case 2: // V_INTERP_MOV_F32
            setVgpr(ctx, inst.vdst, attr);
            break;
        default:
            break;
    }
}

void ShaderTranslator::translateBRANCH(TranslationContext& ctx, const GcnInstruction& inst) {
    // Branch/flow control
    SpirvBuilder& b = *ctx.builder;

    switch (inst.opcode) {
        case 0: // s_branch
            b.addBranch(ctx.current_block + inst.branch_offset);
            break;
        case 1: // s_cbranch_vccz
            b.addBranchConditional(getVcc(ctx),
                                   ctx.current_block + inst.branch_offset,
                                   ctx.current_block + 1);
            break;
        case 2: // s_cbranch_vccnz
            b.addBranchConditional(getVcc(ctx),
                                   ctx.current_block + 1,
                                   ctx.current_block + inst.branch_offset);
            break;
        default:
            break;
    }
}

uint32_t ShaderTranslator::getSgpr(TranslationContext& ctx, int reg) {
    auto it = ctx.sgpr_map.find(reg);
    if (it != ctx.sgpr_map.end()) {
        return it->second;
    }
    // Create new variable for this SGPR
    SpirvBuilder& b = *ctx.builder;
    uint32_t id = b.addVariable(b.types().int32_type, 0); // Function scope
    ctx.sgpr_map[reg] = id;
    return id;
}

uint32_t ShaderTranslator::getVgpr(TranslationContext& ctx, int reg) {
    auto it = ctx.vgpr_map.find(reg);
    if (it != ctx.vgpr_map.end()) {
        return it->second;
    }
    // Create new variable for this VGPR
    SpirvBuilder& b = *ctx.builder;
    uint32_t id = b.addVariable(b.types().float_type, 0); // Function scope
    ctx.vgpr_map[reg] = id;
    return id;
}

uint32_t ShaderTranslator::getVcc(TranslationContext& ctx) {
    auto it = ctx.vcc_map.find(0);
    if (it != ctx.vcc_map.end()) {
        return it->second;
    }
    SpirvBuilder& b = *ctx.builder;
    uint32_t id = b.addVariable(b.types().bool_type, 0);
    ctx.vcc_map[0] = id;
    return id;
}

uint32_t ShaderTranslator::getExec(TranslationContext& ctx) {
    auto it = ctx.exec_map.find(0);
    if (it != ctx.exec_map.end()) {
        return it->second;
    }
    SpirvBuilder& b = *ctx.builder;
    uint32_t id = b.addVariable(b.types().int32_type, 0);
    ctx.exec_map[0] = id;
    return id;
}

void ShaderTranslator::setSgpr(TranslationContext& ctx, int reg, uint32_t value) {
    ctx.sgpr_map[reg] = value;
}

void ShaderTranslator::setVgpr(TranslationContext& ctx, int reg, uint32_t value) {
    ctx.vgpr_map[reg] = value;
}

void ShaderTranslator::setVcc(TranslationContext& ctx, uint32_t value) {
    ctx.vcc_map[0] = value;
}

void ShaderTranslator::setExec(TranslationContext& ctx, uint32_t value) {
    ctx.exec_map[0] = value;
}

} // namespace p2gpu

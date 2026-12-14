/* GCN instruction decode: decodes GCN shader machine code into an intermediate
 * representation for translation to SPIR-V.
 *
 * This is a vendored derivative of shadPS4's video core GCN decoder.
 * Original copyright and license headers from shadPS4 are preserved. */
#pragma once

#include <cstdint>
#include <vector>
#include <string>
#include <array>
#include <unordered_map>
#include <memory>
#include <sstream>
#include <iomanip>

namespace p2gpu {

// GCN instruction encoding classes
enum class GcnEncoding : uint8_t {
    SOP1     = 0,  // 9-bit opcode, 1 dest, 1 src
    SOPP     = 1,  // 9-bit opcode, 1 src
    SOPC     = 2,  // 9-bit opcode, 2 src
    VOP1     = 3,  // 7-bit opcode, 1 dest, 1 src
    VOPC     = 4,  // 7-bit opcode, 2 src, 1 VCC
    VOP2     = 5,  // 6-bit opcode, 1 dest, 2 src
    VOP3     = 6,  // Extended opcode, flexible operands
    SMRD     = 7,  // Scalar memory read
    SOPK     = 8,  // Scalar with immediate
    SOP2     = 9,  // Scalar two sources
    MIMG     = 10, // Image/sample
    MUBUF    = 11, // Memory buffer
    MTBUF    = 12, // Typed buffer
    MIMG_V   = 13, // Image with VGPR address
    EXP      = 14, // Export
    VINTRP   = 15, // Interpolation
    FLAT     = 16, // Flat memory
    GDS      = 17, // GDS
    LDS      = 18, // LDS
    DS       = 19, // DS
    BRANCH   = 20, // Branch/flow control
    INVALID  = 255,
};

// GCN instruction (decoded)
struct GcnInstruction {
    GcnEncoding encoding = GcnEncoding::INVALID;
    uint32_t opcode = 0;
    uint32_t raw_dwords[2] = {0, 0}; // Up to 2 dwords
    int num_dwords = 1;

    // Operands (decoded based on encoding)
    // Scalar registers
    int sdst = -1;
    int ssrc0 = -1, ssrc1 = -1, ssrc2 = -1;
    // Vector registers
    int vdst = -1;
    int vsrc0 = -1, vsrc1 = -1, vsrc2 = -1;
    // Immediate values
    uint32_t simm16 = 0;
    int simm16_signed = 0;
    float fimm32 = 0.0f;

    // VOP3 modifiers
    bool vop3_omod = false;
    bool vop3_clamp = false;
    bool vop3_abs[3] = {false, false, false};
    bool vop3_neg[3] = {false, false, false};

    // MIMG specific
    uint32_t mimg_op = 0;
    uint32_t mimg_dim = 0;
    uint32_t mimg_dmask = 0;
    uint32_t mimg_unorm = 0;
    uint32_t mimg_da = 0;
    uint32_t mimg_r128 = 0;
    uint32_t mimg_a16 = 0;
    uint32_t mimg_d16 = 0;
    uint32_t mimg_lwe = 0;
    uint32_t mimg_tfe = 0;
    uint32_t mimg_slc = 0;
    uint32_t mimg_dlc = 0;
    int mimg_vaddr = -1;
    int mimg_vdata = -1;
    int mimg_srsrc = -1;
    int mimg_ssamp = -1;

    // EXP specific
    uint32_t exp_target = 0;
    uint32_t exp_compr = 0;
    uint32_t exp_vm = 0;
    int exp_src0 = -1, exp_src1 = -1, exp_src2 = -1, exp_src3 = -1;

    // Branch specific
    uint32_t branch_offset = 0;

    // Disassembly string
    std::string disasm;

    // MIMG specific fields
    int vaddr = -1;
    int vdata = -1;
    int srsrc = -1;
    int ssamp = -1;
    bool has_image_sample = false;
};

// Shader metadata (from ELF/GCN header)
struct ShaderMetadata {
    uint32_t num_sgprs = 0;
    uint32_t num_vgprs = 0;
    uint32_t scratch_size = 0;
    uint32_t lds_size = 0;
    uint32_t wavefront_size = 64;
    uint32_t workgroup_size_x = 1;
    uint32_t workgroup_size_y = 1;
    uint32_t workgroup_size_z = 1;
    bool enable_sgpr_private_segment = false;
    bool enable_sgpr_dispatch_id = false;
    bool enable_sgpr_queue_id = false;
    bool enable_sgpr_workgroup_id_x = false;
    bool enable_sgpr_workgroup_id_y = false;
    bool enable_sgpr_workgroup_id_z = false;
    bool enable_vgpr_workitem_id = false;
    uint32_t user_sgpr_count = 0;
    uint32_t user_sgpr_base = 0;
    uint32_t system_sgpr_count = 0;
    // Shader code
    std::vector<uint32_t> code;
};

// Decoded shader program
struct DecodedShader {
    ShaderMetadata metadata;
    std::vector<GcnInstruction> instructions;
    std::unordered_map<uint32_t, uint32_t> labels; // offset -> instruction index

    // Analysis results
    bool has_image_sample = false;
    bool has_image_load = false;
    bool has_buffer_load = false;
    bool has_export_position = false;
    bool has_export_color = false;
    uint32_t max_vgpr_used = 0;
    uint32_t max_sgpr_used = 0;
};

// GCN decoder class
class GcnDecoder {
public:
    GcnDecoder() = default;
    ~GcnDecoder() = default;

    // Decode a shader binary
    bool decode(const uint32_t* code_dwords, size_t num_dwords,
                DecodedShader& out_shader);

    // Disassemble a single instruction
    static std::string disassemble(const GcnInstruction& inst);

    // Get encoding from first dword
    static GcnEncoding getEncoding(uint32_t dword);

private:
    // Decode helpers for each encoding
    bool decodeSOP1(uint32_t dword, GcnInstruction& inst);
    bool decodeSOPP(uint32_t dword, GcnInstruction& inst);
    bool decodeSOPC(uint32_t dword, GcnInstruction& inst);
    bool decodeVOP1(uint32_t dword, GcnInstruction& inst);
    bool decodeVOPC(uint32_t dword, GcnInstruction& inst);
    bool decodeVOP2(uint32_t dword, GcnInstruction& inst);
    bool decodeVOP3(const uint32_t* dwords, GcnInstruction& inst);
    bool decodeSMRD(uint32_t dword, GcnInstruction& inst);
    bool decodeSOPK(uint32_t dword, GcnInstruction& inst);
    bool decodeSOP2(uint32_t dword, GcnInstruction& inst);
    bool decodeMIMG(const uint32_t* dwords, GcnInstruction& inst);
    bool decodeMUBUF(const uint32_t* dwords, GcnInstruction& inst);
    bool decodeMTBUF(const uint32_t* dwords, GcnInstruction& inst);
    bool decodeEXP(uint32_t dword, GcnInstruction& inst);
    bool decodeVINTRP(uint32_t dword, GcnInstruction& inst);
    bool decodeBRANCH(uint32_t dword, GcnInstruction& inst);

    // Register name helpers
    static const char* sgprName(int reg);
    static const char* vgprName(int reg);
    static const char* vccName();
    static const char* execName();

    // Opcode name tables
    static const char* getSop1Name(uint32_t opcode);
    static const char* getSoppName(uint32_t opcode);
    static const char* getSopcName(uint32_t opcode);
    static const char* getVop1Name(uint32_t opcode);
    static const char* getVopcName(uint32_t opcode);
    static const char* getVop2Name(uint32_t opcode);
    static const char* getVop3Name(uint32_t opcode);
    static const char* getSmrdName(uint32_t opcode);
    static const char* getSopkName(uint32_t opcode);
    static const char* getSop2Name(uint32_t opcode);
    static const char* getMimgName(uint32_t opcode);
    static const char* getExpName(uint32_t target);
};

// SPIR-V translation target
enum class SpirvTarget {
    Vertex,
    Fragment,
    Compute,
};

// SPIR-V instruction (simplified)
struct SpirvInstruction {
    uint32_t opcode;
    std::vector<uint32_t> operands;
    std::string debug_name;
};

// SPIR-V module builder (minimal for our needs)
class SpirvBuilder {
public:
    SpirvBuilder(SpirvTarget target);
    ~SpirvBuilder();

    // Module structure
    void addCapability(uint32_t cap);
    void addExtension(const std::string& ext);
    void addMemoryModel(uint32_t addressing, uint32_t memory);
    uint32_t addEntryPoint(uint32_t execution_model, const std::string& name,
                           const std::vector<uint32_t>& interfaces);
    void addExecutionMode(uint32_t entry_point, uint32_t mode, uint32_t arg = 0);
    void addSimpleExecutionMode(uint32_t entry_point, uint32_t mode);
    void addExecutionMode(uint32_t entry_point, uint32_t mode,
                          uint32_t arg1, uint32_t arg2);
    uint32_t reserveId();
    uint32_t addTypeFunction(uint32_t return_type, const std::vector<uint32_t>& params);
    uint32_t addVariableWithId(uint32_t id, uint32_t type, uint32_t storage_class);
    void addDecorations(uint32_t target, uint32_t decoration, uint32_t arg = 0);
    void addMemberDecorate(uint32_t struct_type, uint32_t member,
                           uint32_t decoration, uint32_t arg = 0);

    // Type system
    uint32_t addTypeVoid();
    uint32_t addTypeBool();
    uint32_t addTypeInt(uint32_t width, uint32_t signedness);
    uint32_t addTypeFloat(uint32_t width);
    uint32_t addTypeVector(uint32_t component_type, uint32_t count);
    uint32_t addTypeMatrix(uint32_t column_type, uint32_t columns);
    uint32_t addTypePointer(uint32_t storage_class, uint32_t pointee_type);
    uint32_t addTypeArray(uint32_t element_type, uint32_t length_id);
    uint32_t addTypeStruct(const std::vector<uint32_t>& member_types);
    uint32_t addTypeImage(uint32_t sampled_type, uint32_t dim, uint32_t depth,
                          uint32_t arrayed, uint32_t ms, uint32_t sampled,
                          uint32_t format, uint32_t access = 0);
    uint32_t addTypeSampler();
    uint32_t addTypeSampledImage(uint32_t image_type);

    // Constants
    uint32_t addConstant(uint32_t type, const std::vector<uint32_t>& values);
    uint32_t addConstantComposite(uint32_t type, const std::vector<uint32_t>& constituents);
    uint32_t addConstantNull(uint32_t type);
    uint32_t addUndef(uint32_t type);

    // Variables
    uint32_t addVariable(uint32_t type, uint32_t storage_class,
                         uint32_t initializer = 0);
    uint32_t addGlobalVariable(uint32_t type, uint32_t storage_class,
                               const std::string& name = "");

    // Function
    uint32_t addFunction(uint32_t return_type, uint32_t function_control,
                         uint32_t function_type);
    uint32_t addFunctionParameter(uint32_t type);
    void addFunctionEnd();
    uint32_t addLabel();
    void addBranch(uint32_t target);
    void addBranchConditional(uint32_t condition, uint32_t true_label,
                              uint32_t false_label);
    void addReturn();
    void addReturnValue(uint32_t value);

    // Memory access
    uint32_t addLoad(uint32_t type, uint32_t pointer, uint32_t memory_access = 0);
    uint32_t addStore(uint32_t pointer, uint32_t object, uint32_t memory_access = 0);
    uint32_t addAccessChain(uint32_t type, uint32_t base,
                            const std::vector<uint32_t>& indexes);
    uint32_t addInBoundsAccessChain(uint32_t type, uint32_t base,
                                    const std::vector<uint32_t>& indexes);

    // Arithmetic
    uint32_t addFAdd(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addFSub(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addFMul(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addFDiv(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addFNegate(uint32_t type, uint32_t op);
    uint32_t addIAdd(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addISub(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addIMul(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addConvertFToU(uint32_t type, uint32_t op);
    uint32_t addConvertFToS(uint32_t type, uint32_t op);
    uint32_t addConvertSToF(uint32_t type, uint32_t op);
    uint32_t addConvertUToF(uint32_t type, uint32_t op);
    uint32_t addBitcast(uint32_t type, uint32_t op);

    // Vector operations
    uint32_t addCompositeConstruct(uint32_t type,
                                   const std::vector<uint32_t>& constituents);
    uint32_t addCompositeExtract(uint32_t type, uint32_t composite,
                                 const std::vector<uint32_t>& indexes);
    uint32_t addVectorShuffle(uint32_t type, uint32_t v1, uint32_t v2,
                              const std::vector<uint32_t>& components);

    // Texture/Sampling
    uint32_t addSampledImage(uint32_t image, uint32_t sampler);
    uint32_t addImageSampleImplicitLod(uint32_t type, uint32_t sampled_image,
                                       uint32_t coordinate,
                                       uint32_t image_operands = 0);
    uint32_t addImageSampleExplicitLod(uint32_t type, uint32_t sampled_image,
                                       uint32_t coordinate, uint32_t lod,
                                       uint32_t image_operands = 0);

    // Control flow
    uint32_t addSelectionMerge(uint32_t merge_block, uint32_t control);
    uint32_t addLoopMerge(uint32_t merge_block, uint32_t continue_block,
                          uint32_t control);
    void addBranchConditional(uint32_t condition, uint32_t true_label,
                              uint32_t false_label, uint32_t branch_weights);

    // Debug
    void setName(uint32_t id, const std::string& name);
    void setDecorateString(uint32_t target, uint32_t decoration,
                           const std::string& str);

    // Comparison
    uint32_t addIEqual(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addINotEqual(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addSGreaterThan(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addSGreaterThanEqual(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addSLessThan(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addSLessThanEqual(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addFOrdEqual(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addFOrdNotEqual(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addFOrdLessThan(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addFOrdLessThanEqual(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addFOrdGreaterThan(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addFOrdGreaterThanEqual(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addSelect(uint32_t type, uint32_t condition, uint32_t op1, uint32_t op2);

    // Extended-precision maths, through GLSL.std.450
    uint32_t addSqrt(uint32_t type, uint32_t op);
    uint32_t addFloor(uint32_t type, uint32_t op);
    uint32_t addCeil(uint32_t type, uint32_t op);
    uint32_t addRound(uint32_t type, uint32_t op);
    uint32_t addSin(uint32_t type, uint32_t op);
    uint32_t addCos(uint32_t type, uint32_t op);
    uint32_t addExp(uint32_t type, uint32_t op);
    uint32_t addLog(uint32_t type, uint32_t op);
    uint32_t addFMin(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addFMax(uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t addFConvert(uint32_t type, uint32_t op);

    // Type IDs the builder has already emitted, so a translator can reuse them
    // instead of re-adding a type. Zero means the type has not been added yet.
    struct TypeIds {
        uint32_t void_type = 0;
        uint32_t bool_type = 0;
        uint32_t int32_type = 0;
        uint32_t uint32_type = 0;
        uint32_t float_type = 0;
        uint32_t vec2_type = 0;
        uint32_t vec3_type = 0;
        uint32_t vec4_type = 0;
        uint32_t mat4_type = 0;
    };
    TypeIds types() const;

    // Build final SPIR-V binary
    std::vector<uint32_t> build();

private:
    uint32_t emitBinary(uint32_t opcode, uint32_t type, uint32_t op1, uint32_t op2);
    uint32_t glslExt();
    uint32_t addExtInst(uint32_t type, uint32_t instruction, const std::vector<uint32_t>& operands);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace p2gpu

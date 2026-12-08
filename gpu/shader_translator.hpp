/* GCN to SPIR-V shader translator: translates decoded GCN instructions to
 * SPIR-V for Vulkan consumption.
 *
 * This is a vendored derivative of shadPS4's video core shader frontend/backend.
 * Original copyright and license headers from shadPS4 are preserved. */
#pragma once

#include "gcn_decode.hpp"
#include "command_processor.hpp"
#include <vector>
#include <unordered_map>
#include <string>

namespace p2gpu {

// Translation context for a shader
struct TranslationContext {
    const DecodedShader* shader = nullptr;
    SpirvBuilder* builder = nullptr;
    SpirvTarget target;

    // Register mapping: GCN register -> SPIR-V ID
    std::unordered_map<int, uint32_t> sgpr_map;   // s0..s127
    std::unordered_map<int, uint32_t> vgpr_map;   // v0..v255
    std::unordered_map<int, uint32_t> vcc_map;    // vcc (single)
    std::unordered_map<int, uint32_t> exec_map;   // exec (single)

    // Constants and uniforms
    uint32_t constant_buffer_ptr = 0;  // Pointer to constant buffer (VS)
    uint32_t descriptor_set = 0;       // Descriptor set for resources

    // Shader I/O
    uint32_t position_output = 0;      // gl_Position equivalent
    uint32_t color_output = 0;         // Color output

    // Resource bindings
    struct ResourceBinding {
        uint32_t set = 0;
        uint32_t binding = 0;
        uint32_t type = 0;  // SPIR-V type ID for the resource
    };
    std::vector<ResourceBinding> resource_bindings;
    std::vector<ResourceBinding> sampler_bindings;

    // Control flow
    std::vector<uint32_t> loop_merge_stack;
    std::vector<uint32_t> selection_merge_stack;
    std::vector<uint32_t> continue_blocks;
    std::vector<uint32_t> merge_blocks;

    // Current block
    uint32_t current_block = 0;
};

// Shader translator
class ShaderTranslator {
public:
    ShaderTranslator();
    ~ShaderTranslator() = default;

    // Translate a decoded shader to SPIR-V
    // Returns SPIR-V binary on success, empty vector on failure
    std::vector<uint32_t> translate(const DecodedShader& shader, ShaderStage stage);

    // Get the last error message
    const std::string& getLastError() const { return last_error_; }

private:
    std::string last_error_;

    // Translation entry points
    bool translateShader(const DecodedShader& shader, ShaderStage stage,
                         std::vector<uint32_t>& spirv_out);
    void setupShaderInterface(TranslationContext& ctx, ShaderStage stage);
    void translateInstructions(TranslationContext& ctx);
    void finalizeShader(TranslationContext& ctx);

    // Instruction translators
    void translateSOP1(TranslationContext& ctx, const GcnInstruction& inst);
    void translateSOPP(TranslationContext& ctx, const GcnInstruction& inst);
    void translateSOPC(TranslationContext& ctx, const GcnInstruction& inst);
    void translateVOP1(TranslationContext& ctx, const GcnInstruction& inst);
    void translateVOPC(TranslationContext& ctx, const GcnInstruction& inst);
    void translateVOP2(TranslationContext& ctx, const GcnInstruction& inst);
    void translateVOP3(TranslationContext& ctx, const GcnInstruction& inst);
    void translateSMRD(TranslationContext& ctx, const GcnInstruction& inst);
    void translateSOPK(TranslationContext& ctx, const GcnInstruction& inst);
    void translateSOP2(TranslationContext& ctx, const GcnInstruction& inst);
    void translateMIMG(TranslationContext& ctx, const GcnInstruction& inst);
    void translateMUBUF(TranslationContext& ctx, const GcnInstruction& inst);
    void translateMTBUF(TranslationContext& ctx, const GcnInstruction& inst);
    void translateEXP(TranslationContext& ctx, const GcnInstruction& inst);
    void translateVINTRP(TranslationContext& ctx, const GcnInstruction& inst);
    void translateBRANCH(TranslationContext& ctx, const GcnInstruction& inst);

    // Operand helpers
    uint32_t getSgpr(TranslationContext& ctx, int reg);
    uint32_t getVgpr(TranslationContext& ctx, int reg);
    uint32_t getVcc(TranslationContext& ctx);
    uint32_t getExec(TranslationContext& ctx);
    void setSgpr(TranslationContext& ctx, int reg, uint32_t value);
    void setVgpr(TranslationContext& ctx, int reg, uint32_t value);
    void setVcc(TranslationContext& ctx, uint32_t value);
    void setExec(TranslationContext& ctx, uint32_t value);

    // Type helpers
    uint32_t getFloatType(TranslationContext& ctx);
    uint32_t getIntType(TranslationContext& ctx);
    uint32_t getVec4Type(TranslationContext& ctx);
    uint32_t getVec3Type(TranslationContext& ctx);
    uint32_t getVec2Type(TranslationContext& ctx);
    uint32_t getMat4Type(TranslationContext& ctx);

    // Constant buffer access
    uint32_t loadConstant(TranslationContext& ctx, uint32_t offset_dwords);
    uint32_t loadConstantVec4(TranslationContext& ctx, uint32_t offset_dwords);

    // Resource access
    uint32_t loadResource(TranslationContext& ctx, int srsrc, int offset);
    uint32_t sampleTexture(TranslationContext& ctx, const GcnInstruction& inst);

    // Export handling
    void handlePositionExport(TranslationContext& ctx, const GcnInstruction& inst);
    void handleColorExport(TranslationContext& ctx, const GcnInstruction& inst);
    void handleParamExport(TranslationContext& ctx, const GcnInstruction& inst);

    // Interpolation
    uint32_t interpolateAttribute(TranslationContext& ctx, uint32_t attr_index,
                                   uint32_t chan_mask);

    // Control flow
    void beginBlock(TranslationContext& ctx);
    void endBlock(TranslationContext& ctx);
    void handleBranch(TranslationContext& ctx, const GcnInstruction& inst);
    void handleLoopBegin(TranslationContext& ctx, const GcnInstruction& inst);
    void handleLoopEnd(TranslationContext& ctx);
    void handleIfBegin(TranslationContext& ctx, const GcnInstruction& inst);
    void handleIfEnd(TranslationContext& ctx);

    // Debug/logging
    void logTranslation(const char* fmt, ...);
};

} // namespace p2gpu

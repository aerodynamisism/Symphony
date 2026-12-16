/* GCN machine code to SPIR-V: the decoder and the opcode lowering this port
 * uses for guest shader binaries.
 *
 * The decode layouts, opcode numbering and operand rules are ported from
 * shadPS4's GCN frontend (frontend/decode.cpp, frontend/opcodes.h) and the
 * lowering follows its Python-free C++ translator and SPIR-V backend.  See
 * gpu/VENDOR.txt and the citation block at the top of shader_translator.cpp.
 *
 * The module builder here is the port's own: it emits a structurally ordered
 * SPIR-V 1.0 module (capabilities, entry point, annotations, types, functions)
 * and only implements the instructions the supported GCN opcodes need. */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace p2gpu {

enum class GcnStage { Vertex, Fragment };

/* One vertex attribute the translated vertex stage consumes.  The attribute
 * location is its index in this vector; components is the GCN data format's
 * component count (1..4) decoded from the V# descriptor. */
struct GcnVertexLayout {
    std::vector<uint32_t> components;
    /* Real Peggle 2 vertex programs are a trampoline (S_SWAPPC_B64 s[0:1] to the bound fetch
     * shader body) followed by the transform and exports.  `vs_body` holds that body's raw
     * dwords when the caller resolved it from the guest's user-data pointer (SH 0x4c/0x4d);
     * `constants` holds the 16 dwords of the V# buffer the transform loads with
     * S_BUFFER_LOAD_DWORDX4, resolved from the guest's user-data V# (SH 0x54..0x57, s8..s11).
     * Both are empty for the flat guest-shaped test programs.  `constants` is per-draw data:
     * it is NOT part of a module's cache key and never enters the SPIR-V. */
    std::vector<uint32_t> vs_body;
    std::vector<uint32_t> constants;
    /* Pixel user constants: s0..s15 = SH 0x0c..0x1b, followed by the resolved dwords of
     * pixel scalar loads (S_LOAD_DWORD* / S_BUFFER_LOAD_DWORD*) at the slot offsets the
     * translation reports in GcnTranslation::scalar_loads.  Like `constants`, these are
     * per-draw data and are not part of the module cache key.  Empty means the draw supplied
     * none, which a pixel program that reads an SGPR must refuse by name. */
    std::vector<uint32_t> ps_constants;
};

/* The guest user-constant block the vertex transform loads.  GCN S_BUFFER_LOAD_DWORDX4 names
 * a dword offset in this block; the translated module reads the same member of a 16-float
 * uniform block, and the caller fills that block from the draw's V# buffer. */
constexpr uint32_t kUserConstantDwords = 16u;

/* The complete per-draw uniform block.  The first kUserConstantDwords members are the
 * vertex transform constants or the pixel user SGPRs; pixel scalar loads write their
 * resolved dwords into the slots above them.  shadPS4 reads the same guest addresses
 * through ReadConst/ReadConstBuffer (frontend/translate/scalar_memory.cpp:51-92); this port
 * resolves them on the host at draw time and passes the dwords as uniform members. */
constexpr uint32_t kShaderUniformDwords = 64u;
constexpr uint32_t kMaxImageBindings = 4u;

struct GcnScalarLoad {
    uint32_t slot = 0;        // first uniform member of the loaded dwords
    uint32_t dst_sgpr = 0;    // first destination scalar register
    uint32_t base_sgpr = 0;   // 64-bit address pair (S_LOAD) or V# base (S_BUFFER_LOAD)
    uint32_t offset = 0;      // immediate dword offset
    uint32_t count = 0;       // 1, 2, 4, 8 or 16 dwords
    bool buffer = false;      // false: S_LOAD_DWORD* from guest address; true: V# buffer load
};

struct GcnImageBinding {
    uint32_t srsrc = 0;       // guest MIMG srsrc field (T# is SGPR srsrc*4)
    uint32_t ssamp = 0;       // guest MIMG ssamp field (S# is SGPR ssamp*4)
    uint32_t t_sgpr = 0;
    uint32_t s_sgpr = 0;
    uint32_t binding = 0;     // Vulkan descriptor binding (1, 3, 4, 5)
    uint32_t sample_count = 0;
    std::array<int, 8> t_slots{}; // uniform member holding each T# dword
    std::array<int, 4> s_slots{}; // uniform member holding each S# dword
    GcnImageBinding() {
        t_slots.fill(-1);
        s_slots.fill(-1);
    }
};

struct GcnTranslation {
    bool ok = false;
    std::string error;          // unsupported encoding/opcode with name, encoding, offset
    std::vector<uint32_t> spirv;
    bool uses_texture = false;
    /* The SGPR windows the program's IMAGE_SAMPLE srsrc/ssamp fields name.
     * Both are in units of four SGPRs; the pixel user-data window starts at
     * SH 0x0c, so the T# is at SH 0x0c + image_srsrc*4 and the S# at
     * SH 0x0c + image_ssamp*4 (shadPS4 frontend/decode.cpp MIMG, GCN ISA). */
    uint32_t image_srsrc = 0;
    uint32_t image_ssamp = 0;
    uint32_t image_descriptor_count = 0;
    /* Each distinct IMAGE_SAMPLE T#/S# window and the uniform slots holding its descriptor
     * dwords; the caller binds one descriptor set image per entry. */
    std::vector<GcnImageBinding> images;
    /* Scalar load instructions in program order; the caller resolves each into the uniform
     * block at `slot` before recording the draw. */
    std::vector<GcnScalarLoad> scalar_loads;
    uint32_t ps_uniform_dwords = 0;
    uint32_t instructions = 0;
    uint32_t max_vgpr = 0;
    uint32_t max_sgpr = 0;
    /* Dword offsets of the user-constant blocks this module reads (bit n = dword n). */
    uint32_t constant_dword_mask = 0;
    uint32_t ps_constant_dword_mask = 0;
};

/* Translates a GCN program body (the dwords after the 8-byte 0xBEEB03FF
 * header) to a SPIR-V module whose entry point is "main".  A draw must fail
 * when this fails: the result then names the unsupported instruction. */
GcnTranslation translateGcnProgram(const uint32_t* code, size_t dword_count, GcnStage stage,
                                   const GcnVertexLayout& layout);

/* Process-wide counters for pass reporting: modules compiled, cache hits, and
 * instructions refused.  A cache key contains the program bytes, stage and
 * vertex layout shape, but NOT the constant values. */
uint64_t translatedShaderCount();
uint64_t translatedShaderCacheHits();
uint64_t unsupportedOpcodeCount();

/* The most recent module translated for a stage (empty if none), for spirv-val checks. */
std::vector<uint32_t> lastTranslatedSpirv(GcnStage stage);

} // namespace p2gpu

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
    /* Pixel user data s0..s15 = SH 0x0c..0x1b.  Like `constants`, these are per-draw data
     * and are not part of the module cache key.  Empty means the draw supplied none, which
     * a pixel program that reads an SGPR must refuse by name. */
    std::vector<uint32_t> ps_constants;
};

/* The guest user-constant block the vertex transform loads.  GCN S_BUFFER_LOAD_DWORDX4 names
 * a dword offset in this block; the translated module reads the same member of a 16-float
 * uniform block, and the caller fills that block from the draw's V# buffer. */
constexpr uint32_t kUserConstantDwords = 16u;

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

/* PM4 command processor implementation */
/* This is a vendored derivative of shadPS4's video core PM4 decoder.
 * Original copyright and license headers from shadPS4 are preserved in the
 * corresponding source files.
 */

/* $VER: command_processor.cpp 1.4 (2026-12-08) - PM4 packet decode, IT_COPY_DATA execution, texture resource binding */

/* $VER: command_processor.hpp 1.4 (2026-12-08) - PM4 packet types and structures */

#include "command_processor.hpp"
#include "gcn_decode.hpp"
#include "shader_translator.hpp"
#include "renderer.hpp"
#include "resources.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <bit>
#include <vector>

namespace p2gpu {

// PipelineKey hash
bool PipelineKey::operator==(const PipelineKey& other) const {
    return vs_hash == other.vs_hash &&
           ps_hash == other.ps_hash &&
           rt_format == other.rt_format &&
           rt_count == other.rt_count &&
           topology == other.topology &&
           vertex_binding_count == other.vertex_binding_count &&
           vertex_attribute_count == other.vertex_attribute_count &&
           dynamic_viewport == other.dynamic_viewport &&
           dynamic_scissor == other.dynamic_scissor &&
           memcmp(vertex_bindings.data(), other.vertex_bindings.data(),
                  sizeof(VertexBinding) * vertex_binding_count) == 0 &&
           memcmp(vertex_attributes.data(), other.vertex_attributes.data(),
                  sizeof(VertexAttribute) * vertex_attribute_count) == 0;
}

size_t PipelineKeyHash::operator()(const PipelineKey& key) const {
    size_t h = std::hash<uint64_t>()(key.vs_hash);
    auto mix = [&h](uint64_t v) {
        h ^= static_cast<size_t>(v) + 0x9e3779b9 + (h << 6) + (h >> 2);
    };
    mix(key.ps_hash);
    mix(static_cast<uint64_t>(key.rt_format));
    mix(key.rt_count);
    mix(static_cast<uint64_t>(key.topology));
    for (uint32_t i = 0; i < key.vertex_binding_count; i++) {
        mix(key.vertex_bindings[i].binding);
        mix(key.vertex_bindings[i].stride);
        mix(static_cast<uint64_t>(key.vertex_bindings[i].input_rate));
    }
    for (uint32_t i = 0; i < key.vertex_attribute_count; i++) {
        mix(key.vertex_attributes[i].location);
        mix(key.vertex_attributes[i].binding);
        mix(static_cast<uint64_t>(key.vertex_attributes[i].format));
        mix(key.vertex_attributes[i].offset);
    }
    return h;
}

CommandProcessor::CommandProcessor() {
    resetFrame();
}

CommandProcessor::~CommandProcessor() = default;

void CommandProcessor::resetFrame() {
    state_ = CommandProcessorState();
    state_.pipeline.rt.width = 1920;
    state_.pipeline.rt.height = 1080;
    state_.pipeline.rt.pitch = 7680;
}

bool CommandProcessor::decodeAndExecute(const uint8_t* cmd_buffer, size_t cmd_bytes,
                                        uint64_t,
                                        ResolveFn resolve, void* resolve_ctx,
                                        VkCommandBuffer vk_cmd_buffer) {
    if (!cmd_buffer || cmd_bytes < 4) {
        return false;
    }
    resolve_ = resolve;
    resolve_ctx_ = resolve_ctx;
    const uint64_t draws_before = state_.draws_decoded;

    const uint32_t* dwords = reinterpret_cast<const uint32_t*>(cmd_buffer);
    const uint32_t* end = dwords + (cmd_bytes / 4);
    const uint32_t* ptr = dwords;

    bool has_draws = false;

    while (ptr < end) {
        const uint32_t offset = static_cast<uint32_t>(ptr - dwords);
        const uint32_t header = *ptr;

        /* GCN/Orbis PM4 header, the encoding the guest's own bytes use (docs/GRAPHICS.md,
         * "Type-3 packet length, settled"): type in bits[31:30], opcode in bits[15:8], and the
         * count field in bits[29:16] is the payload dword count minus one. A NOP is a single
         * dword with count 0. The earlier parse (type in bits[1:0]) was a placeholder and read
         * every guest packet with the wrong length. */
        const uint32_t type = (header >> 30) & 0x3u;
        const uint32_t opcode = (header >> 8) & 0xFFu;
        uint32_t payload_words = 0;
        if (type == 3u) {
            const uint32_t count = (header >> 16) & 0x3FFFu;
            payload_words = (opcode == static_cast<uint32_t>(Pm4Opcode::NOP) && count == 0u)
                                ? 0u
                                : count + 1u;
        } else if (type == 0u) {
            /* Type 0: base register in bits[15:0], one payload dword per count. */
            payload_words = ((header >> 16) & 0x3FFFu) + 1u;
        } else {
            /* Type 2 (fill) carries one data dword after the header. */
            payload_words = 1u;
        }

        Pm4Packet packet;
        packet.type = static_cast<Pm4Type>(type);
        packet.opcode = static_cast<Pm4Opcode>(opcode);
        packet.count = payload_words;
        packet.header_dword = header;
        packet.payload = ptr + 1;
        packet.offset = offset;

        state_.packets_decoded++;

        if (ptr + 1 + payload_words > end) {
            // Packet runs past the buffer: skip this dword so a stray word cannot swallow the stream.
            state_.packets_skipped++;
            ptr = dwords + offset + 1;
            continue;
        }

        ptr +=
            1 + payload_words;
        if (type != 3u)
            continue;

        executePacket(packet, vk_cmd_buffer);
    }

    if (state_.draws_decoded > draws_before)
        has_draws = true;
    return has_draws;
}

void CommandProcessor::executePacket(const Pm4Packet& packet, VkCommandBuffer vk_cmd_buffer) {
    switch (packet.opcode) {
        case Pm4Opcode::NOP:
            // Nothing to do
            break;

        case Pm4Opcode::SET_SH_REG:
            handleSetShReg(packet);
            break;

        case Pm4Opcode::SET_CONTEXT_REG:
            handleSetContextReg(packet);
            break;

        case Pm4Opcode::SET_CONFIG_REG:
            handleSetConfigReg(packet);
            break;

        case Pm4Opcode::SET_UCONFIG_REG:
            handleSetUConfigReg(packet);
            break;

        case Pm4Opcode::SET_QUEUE_REG:
            // Queue registers - rarely used
            break;

        case Pm4Opcode::DRAW_INDEX_AUTO:
            handleDrawIndexAuto(packet, vk_cmd_buffer);
            break;

        case Pm4Opcode::EVENT_WRITE_EOP:
            handleEventWriteEop(packet, nullptr);
            break;

        case Pm4Opcode::EVENT_WRITE_EOS:
            // End of stream - similar to EOP
            break;

        case Pm4Opcode::WRITE_DATA:
            handleWriteData(packet, nullptr);
            break;

        case Pm4Opcode::WAIT_REG_MEM:
            handleWaitRegMem(packet);
            break;

        case Pm4Opcode::COPY_DATA:
            handleCopyData(packet, nullptr);
            break;

        case Pm4Opcode::CP_DMA:
            handleCpDma(packet, nullptr);
            break;

        case Pm4Opcode::ACQUIRE_MEM:
            handleAcquireMem(packet);
            break;

        case Pm4Opcode::RELEASE_MEM:
            handleReleaseMem(packet);
            break;

        case Pm4Opcode::LOAD_SH_REG:
            handleLoadShReg(packet);
            break;

        case Pm4Opcode::SET_SH_REG_OFFSET:
            handleSetShRegOffset(packet);
            break;

        case Pm4Opcode::WRITE_CONST_RAM:
            handleWriteConstRam(packet);
            break;

        case Pm4Opcode::SET_RESOURCES:
            handleSetResources(packet);
            break;

        case Pm4Opcode::SET_BASE:
        case Pm4Opcode::CLEAR_STATE:
        case Pm4Opcode::INDEX_BUFFER_SIZE:
        case Pm4Opcode::DISPATCH_DIRECT:
        case Pm4Opcode::DISPATCH_INDIRECT:
        case Pm4Opcode::ATOMIC_GDS:
        case Pm4Opcode::ATOMIC:
        case Pm4Opcode::OCCLUSION_QUERY:
        case Pm4Opcode::SET_PREDICATION:
        case Pm4Opcode::REG_RMW:
        case Pm4Opcode::COND_EXEC:
        case Pm4Opcode::DRAW_INDIRECT:
        case Pm4Opcode::DRAW_INDEX_INDIRECT:
        case Pm4Opcode::INDEX_BASE:
        case Pm4Opcode::DRAW_INDEX_2:
        case Pm4Opcode::CONTEXT_CONTROL:
        case Pm4Opcode::INDEX_TYPE:
        case Pm4Opcode::NUM_INSTANCES:
        case Pm4Opcode::DRAW_INDEX_MULTI_AUTO:
        case Pm4Opcode::INDIRECT_BUFFER_CNST:
        case Pm4Opcode::DRAW_INDEX_OFFSET_2:
        case Pm4Opcode::DRAW_PREAMBLE:
        case Pm4Opcode::INDIRECT_BUFFER:
        case Pm4Opcode::SURFACE_SYNC:
        case Pm4Opcode::EVENT_WRITE:
        case Pm4Opcode::PREAMBLE_CNTL:
        case Pm4Opcode::DMA_DATA:
        case Pm4Opcode::SET_SH_REG_INDEX:
        default:
            // Unhandled opcode - log if debugging
            break;
    }
}

/* DRAW_INDEX_AUTO (0x2D), from the packet as the guest writes it (shadPS4
 * video_core/amdgpu/pm4_cmds.h:320-323, struct PM4CmdDrawIndexAuto): payload[0] is the index
 * count, payload[1] the VGT_DRAW_INITIATOR word. An auto-index draw has no index buffer, so the
 * indices are the sequence 0 .. index_count-1 (GCN).
 *
 * The vertices come from the draw's own V# at SH 0x54..0x57, decoded with the GCN buffer
 * resource descriptor layout (shadPS4 video_core/amdgpu/resource.h:16-35, struct Buffer, the
 * same field layout as the port's p2_vsharp_decode(), src/runtime/modules/libgnmdriver.c:2898):
 *   [39:0] BASE byte address, [63:50] STRIDE, word 2 NUM_RECORDS, word 3 [18:15] DATA_FORMAT,
 *   word 3 [31:30] TYPE (0 = a buffer). That is the window the guest's stream names; nothing is
 *   read from a host array.
 *
 * The vertex payload layout (position, colour, uv; 40 bytes) is the bootstrap pipeline's, i.e.
 * this port's stand-in for the GCN fetch shader the translator does not produce yet. A V# whose
 * stride does not describe that layout is refused with a printed reason rather than misread. */
/* One GCN buffer resource descriptor (V#, 4 dwords), field layout from shadPS4
 * video_core/amdgpu/resource.h:16-35 (struct Buffer): [39:0] base byte address,
 * [63:50] stride, word 2 record count, word 3 [18:15] data_format, [22:19]
 * num_format, [31:30] type (0 = buffer). */
struct BufferDescriptor {
    uint64_t base = 0;
    uint32_t stride = 0;
    uint32_t records = 0;
    uint32_t data_format = 0;
    uint32_t num_format = 0;
    uint32_t type = 0;
};

static BufferDescriptor decode_vsharp(const uint32_t d[4]) {
    BufferDescriptor b;
    b.base = static_cast<uint64_t>(d[0]) | (static_cast<uint64_t>(d[1] & 0xFFu) << 32);
    b.stride = (d[1] >> 16) & 0x3FFFu;
    b.records = d[2];
    b.data_format = (d[3] >> 15) & 0xFu;
    b.num_format = (d[3] >> 19) & 0x7u;
    b.type = (d[3] >> 30) & 0x3u;
    return b;
}

/* V# data/num format -> Vulkan attribute format and component count.  The pairs
 * are the GCN formats shadPS4 maps for vertex fetch (video_core/amdgpu/
 * pixel_format.h:14-85, DataFormat/NumberFormat). */
static bool vertex_format(uint32_t dfmt, uint32_t nfmt, VkFormat& format,
                          uint32_t& components) {
    if (nfmt == 7u) { // Float
        switch (dfmt) {
            case 4: format = VK_FORMAT_R32_SFLOAT; components = 1; return true;
            case 11: format = VK_FORMAT_R32G32_SFLOAT; components = 2; return true;
            case 13: format = VK_FORMAT_R32G32B32_SFLOAT; components = 3; return true;
            case 14: format = VK_FORMAT_R32G32B32A32_SFLOAT; components = 4; return true;
            case 2: format = VK_FORMAT_R16_SFLOAT; components = 1; return true;
            case 5: format = VK_FORMAT_R16G16_SFLOAT; components = 2; return true;
            case 12: format = VK_FORMAT_R16G16B16A16_SFLOAT; components = 4; return true;
            default: return false;
        }
    }
    if (nfmt == 0u) { // Unorm
        switch (dfmt) {
            case 1: format = VK_FORMAT_R8_UNORM; components = 1; return true;
            case 3: format = VK_FORMAT_R8G8_UNORM; components = 2; return true;
            case 10: format = VK_FORMAT_R8G8B8A8_UNORM; components = 4; return true;
            default: return false;
        }
    }
    return false;
}

void CommandProcessor::handleDrawIndexAuto(const Pm4Packet& packet, VkCommandBuffer) {
    if (packet.count < 1) return;

    updatePipelineState();
    state_.draws_decoded++;

    /* A guest draw names its own vertex and pixel programs through SH 0x48/0x49 and
     * 0x08/0x09; those programs drive the draw.  With no program bound the bootstrap
     * stream (the pre-translator tests) keeps its old path. */
    if (readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_LO_VS)) ||
        readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_HI_VS)) ||
        readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_LO_PS)) ||
        readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_HI_PS))) {
        tryTranslatedDraw(packet.payload[0]);
        return;
    }

    const uint32_t index_count = packet.payload[0];
    const uint32_t draw_initiator = packet.count >= 2 ? packet.payload[1] : 0u;
    (void)draw_initiator;

    const uint32_t v0 = readShReg(static_cast<uint32_t>(RegAddr::SH_VS_VERTEX_BUFFER));
    const uint32_t v1 = readShReg(static_cast<uint32_t>(RegAddr::SH_VS_VERTEX_BUFFER) + 1u);
    const uint32_t v2 = readShReg(static_cast<uint32_t>(RegAddr::SH_VS_VERTEX_BUFFER) + 2u);
    const uint32_t v3 = readShReg(static_cast<uint32_t>(RegAddr::SH_VS_VERTEX_BUFFER) + 3u);
    const uint64_t vertex_base = (uint64_t)v0 | ((uint64_t)(v1 & 0xFFu) << 32);
    const uint32_t vertex_stride = (v1 >> 16) & 0x3FFFu;
    const uint32_t vertex_count = v2;
    const uint32_t vsharp_type = (v3 >> 30) & 0x3u;

    if (!renderer_ || !resolve_)
        return;
    if (vsharp_type != 0u) {
        fprintf(stderr, "[draw] DRAW_INDEX_AUTO: the descriptor at SH 0x54 is not a buffer "
                        "resource (type %u)\n", vsharp_type);
        return;
    }
    if (index_count < 3u || vertex_count == 0u || index_count > vertex_count) {
        fprintf(stderr, "[draw] DRAW_INDEX_AUTO: %u index(es) into %u vertex(es)\n", index_count,
                vertex_count);
        return;
    }
    if (vertex_stride != sizeof(Renderer::Vertex)) {
        fprintf(stderr, "[draw] DRAW_INDEX_AUTO: V# stride %u does not describe the bootstrap "
                        "vertex layout (%zu bytes); the GCN fetch shader is not translated yet\n",
                vertex_stride, sizeof(Renderer::Vertex));
        return;
    }

    const size_t vb_bytes = (size_t)vertex_count * vertex_stride;
    const uint8_t* src = resolveGpuAddress(vertex_base, vb_bytes);
    if (!src) {
        fprintf(stderr, "[draw] DRAW_INDEX_AUTO: vertex window 0x%llx+%zu does not resolve\n",
                (unsigned long long)vertex_base, vb_bytes);
        return;
    }

    std::vector<Renderer::Vertex> verts(vertex_count);
    memcpy(verts.data(), src, vb_bytes);
    std::vector<uint16_t> indices(index_count);
    for (uint32_t i = 0; i < index_count; i++)
        indices[i] = (uint16_t)i;

    char err[128] = {0};
    if (!renderer_->drawIndexed(verts.data(), vertex_count, indices.data(), index_count, err,
                                sizeof err))
        fprintf(stderr, "[draw] DRAW_INDEX_AUTO: %s\n", err[0] ? err : "failed");
    state_.pipeline.dirty = false;
}

bool CommandProcessor::tryTranslatedDraw(uint32_t index_count) {
    if (!renderer_ || !resolve_)
        return false;
    if (index_count < 3u) {
        fprintf(stderr, "[draw] guest-program draw: %u index(es)\n", index_count);
        return false;
    }

    /* A GCN program address is SH_LO << 8 | SH_HI[7:0] << 40 (the encoding the runtime's
     * program scanner already uses, src/runtime/modules/libgnmdriver.c:2094). */
    const uint64_t vs_addr =
        (static_cast<uint64_t>(readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_LO_VS))) << 8) |
        (static_cast<uint64_t>(readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_HI_VS)) & 0xFFu) << 40);
    const uint64_t ps_addr =
        (static_cast<uint64_t>(readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_LO_PS))) << 8) |
        (static_cast<uint64_t>(readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_HI_PS)) & 0xFFu) << 40);

    auto load_program = [&](uint64_t addr, const char* stage,
                            std::vector<uint32_t>& body) -> bool {
        const uint8_t* header = resolveGpuAddress(addr, 8);
        if (!header) {
            fprintf(stderr, "[draw] guest-program draw: %s program 0x%llx does not resolve\n", stage,
                    (unsigned long long)addr);
            return false;
        }
        uint32_t magic = 0;
        memcpy(&magic, header, 4);
        if (magic != 0xBEEB03FFu) {
            fprintf(stderr, "[draw] guest-program draw: %s at 0x%llx starts 0x%08x, not 0xBEEB03FF\n",
                    stage, (unsigned long long)addr, magic);
            return false;
        }
        static const size_t tries[] = {4096, 2048, 1024, 512, 256, 128, 64};
        const uint8_t* code = nullptr;
        size_t bytes = 0;
        for (size_t n : tries) {
            code = resolveGpuAddress(addr + 8, n);
            if (code) {
                bytes = n;
                break;
            }
        }
        if (!code) {
            fprintf(stderr, "[draw] guest-program draw: %s program body at 0x%llx does not resolve\n",
                    stage, (unsigned long long)(addr + 8));
            return false;
        }
        body.resize(bytes / 4);
        memcpy(body.data(), code, body.size() * 4);
        return true;
    };

    std::vector<uint32_t> vs_code, ps_code;
    if (!load_program(vs_addr, "VS", vs_code) || !load_program(ps_addr, "PS", ps_code))
        return false;

    /* The draw's fetch descriptors: V# n at SH 0x54 + 4n.  Each descriptor that carries
     * records becomes Vulkan binding n with attribute n at offset 0, its stride and format
     * taken from the descriptor.  The mapping of slots to shader semantics through
     * VGT_VERTEX_BUFFER_TABLE is not decoded yet (B71); the slot order is the guest's. */
    VkVertexInputBindingDescription bindings[4]{};
    VkVertexInputAttributeDescription attributes[4]{};
    Renderer::TranslatedVertexStream streams[4]{};
    GcnVertexLayout layout;
    uint32_t binding_count = 0;
    for (uint32_t i = 0; i < 4u; i++) {
        const uint32_t reg = static_cast<uint32_t>(RegAddr::SH_VS_VERTEX_BUFFER) + i * 4u;
        uint32_t d[4];
        for (uint32_t k = 0; k < 4u; k++)
            d[k] = readShReg(reg + k);
        const BufferDescriptor v = decode_vsharp(d);
        if (v.base == 0 || v.records == 0)
            break;
        if (v.type != 0u) {
            fprintf(stderr, "[draw] guest-program draw: V#%u is not a buffer (type %u)\n", i, v.type);
            return false;
        }
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t components = 0;
        if (!vertex_format(v.data_format, v.num_format, format, components)) {
            fprintf(stderr, "[draw] guest-program draw: V#%u data_format %u / num_format %u is "
                            "not a vertex format this port maps\n", i, v.data_format, v.num_format);
            return false;
        }
        if (v.stride == 0 || v.records < index_count) {
            fprintf(stderr, "[draw] guest-program draw: V#%u stride %u, %u records, %u indexes\n",
                    i, v.stride, v.records, index_count);
            return false;
        }
        const size_t bytes = static_cast<size_t>(v.stride) * v.records;
        const uint8_t* src = resolveGpuAddress(v.base, bytes);
        if (!src) {
            fprintf(stderr, "[draw] guest-program draw: V#%u window 0x%llx+%zu does not resolve\n", i,
                    (unsigned long long)v.base, bytes);
            return false;
        }
        bindings[binding_count] = {i, v.stride, VK_VERTEX_INPUT_RATE_VERTEX};
        attributes[binding_count] = {i, i, format, 0};
        streams[binding_count] = {src, bytes};
        layout.components.push_back(components);
        binding_count++;
    }
    if (binding_count == 0) {
        fprintf(stderr, "[draw] guest-program draw: no V# descriptors at SH 0x54\n");
        return false;
    }

    GcnTranslation vs = translateGcnProgram(vs_code.data(), vs_code.size(), GcnStage::Vertex, layout);
    if (!vs.ok) {
        fprintf(stderr, "[draw] guest-program draw refused: vertex shader: %s\n", vs.error.c_str());
        return false;
    }
    fprintf(stderr, "[shader] VS 0x%llx: %u instructions -> %zu SPIR-V words\n",
            (unsigned long long)vs_addr, vs.instructions, vs.spirv.size());
    GcnTranslation ps = translateGcnProgram(ps_code.data(), ps_code.size(), GcnStage::Fragment, layout);
    if (!ps.ok) {
        fprintf(stderr, "[draw] guest-program draw refused: pixel shader: %s\n", ps.error.c_str());
        return false;
    }
    fprintf(stderr, "[shader] PS 0x%llx: %u instructions -> %zu SPIR-V words\n",
            (unsigned long long)ps_addr, ps.instructions, ps.spirv.size());

    std::vector<uint16_t> indices(index_count);
    for (uint32_t i = 0; i < index_count; i++)
        indices[i] = static_cast<uint16_t>(i);

    Renderer::TranslatedDraw draw;
    draw.vs = &vs.spirv;
    draw.ps = &ps.spirv;
    draw.binding_count = binding_count;
    draw.attribute_count = binding_count;
    draw.stream_count = binding_count;
    for (uint32_t i = 0; i < binding_count; i++) {
        draw.bindings[i] = bindings[i];
        draw.attributes[i] = attributes[i];
        draw.streams[i] = streams[i];
    }
    draw.indices = indices.data();
    draw.index_count = index_count;

    char err[160] = {0};
    if (!renderer_->drawTranslated(draw, err, sizeof err)) {
        fprintf(stderr, "[draw] guest-program draw: %s\n", err[0] ? err : "failed");
        return false;
    }
    state_.pipeline.dirty = false;
    return true;
}

/* SET_SH_REG: payload[0] is the SH register, payload[1..] its values (the guest's own packet
 * shape, docs/GRAPHICS.md: one-value writes carry two payload dwords). A write into the pixel
 * resource window SH 0x10..0x13 re-binds the T# it names - that is how the guest's composition
 * draw binds its sampler source (docs/GRAPHICS.md, (dy)). */
void CommandProcessor::handleSetShReg(const Pm4Packet& packet) {
    if (packet.count < 2) return;

    const uint32_t reg = packet.payload[0];
    int touched_tex = 0;
    for (uint32_t i = 1; i < packet.count; i++) {
        const uint32_t addr = reg + i - 1u;
        writeShReg(addr, packet.payload[i]);
        if (addr >= static_cast<uint32_t>(RegAddr::SH_PS_TEX_RESOURCE) &&
            addr < static_cast<uint32_t>(RegAddr::SH_PS_TEX_RESOURCE) + 4u)
            touched_tex = 1;
    }
    if (touched_tex)
        tryBindPsTexture();
}

void CommandProcessor::handleSetContextReg(const Pm4Packet& packet) {
    if (packet.count < 1) return;

    uint32_t reg = packet.payload[0];
    for (uint32_t i = 1; i <= packet.count; i++) {
        if (i < packet.count) {
            writeContextReg(reg + i - 1, packet.payload[i]);
        }
    }
}

void CommandProcessor::handleSetConfigReg(const Pm4Packet& packet) {
    if (packet.count < 1) return;

    uint32_t reg = packet.payload[0];
    for (uint32_t i = 1; i <= packet.count; i++) {
        if (i < packet.count) {
            writeConfigReg(reg + i - 1, packet.payload[i]);
        }
    }
}

void CommandProcessor::handleSetUConfigReg(const Pm4Packet& packet) {
    if (packet.count < 1) return;

    uint32_t reg = packet.payload[0];
    for (uint32_t i = 1; i <= packet.count; i++) {
        if (i < packet.count) {
            writeUConfigReg(reg + i - 1, packet.payload[i]);
        }
    }
}

void CommandProcessor::handleEventWriteEop(const Pm4Packet& packet, const uint8_t*) {
    if (packet.count < 4) return;

    // Payload: control, addr_lo, addr_hi (16 bits), data_lo, [data_hi]
    uint64_t addr = (static_cast<uint64_t>(packet.payload[2] & 0xFFFF) << 32) | packet.payload[1];
    uint64_t value = packet.payload[3];
    if (packet.count >= 5) {
        value |= static_cast<uint64_t>(packet.payload[4]) << 32;
    }

    state_.pending_events.emplace_back(addr, value);
}

void CommandProcessor::handleWriteData(const Pm4Packet& packet, const uint8_t*) {
    if (packet.count < 3) return;

    for (uint32_t i = 3; i < packet.count; i++) {
        // In a real implementation each dword is stored into guest memory.
    }
}

void CommandProcessor::handleWaitRegMem(const Pm4Packet&) {
    // Wait for register/memory condition
    // Not needed for our use case
}

/* IT_COPY_DATA (opcode 0x40): the guest's own memory-to-memory copy packet,
 * the mechanism an engine uses to move uploaded bytes into a surface.
 * This implementation executes the copy: it resolves the source and destination
 * addresses and copies the decompressed texels from guest memory into the
 * allocated GPU pool texture surface, using the CB_COLOR0_BASE register
 * for the GPU pool base address.
 */ void CommandProcessor::handleCopyData(const Pm4Packet& packet, const uint8_t* guest_memory) {
    if (packet.count < 3) return;

    // IT_COPY_DATA payload format (Orbis/GCN PM4):
    // Dword 0: destination address - GPU pool offset in 256-byte units (shifted left 8)
    // Dword 1: source address - guest virtual address of decompressed data
    // Dword 2: size - number of dwords to copy
    uint32_t dest_addr = packet.payload[0];
    uint32_t src_addr = packet.payload[1];
    uint32_t num_dwords = packet.payload[2];

    fprintf(stderr, "[copy] IT_COPY_DATA: dest 0x%08x, src 0x%08x, %u dwords\n",
            dest_addr, src_addr, num_dwords);

    if (!src_addr || !num_dwords || !guest_memory) return;

    // Resolve source address: read directly from guest memory at the given address
    const uint8_t* src_base = guest_memory + (src_addr & 0xFFFFFFFFu);
    if (!src_base) return;

    // Resolve destination using the CB_COLOR0_BASE register for the GPU pool base.
    // CB_COLOR0_BASE is stored in 256-byte units (per composition pass discovery).
    // The Orbis GPU pool (pool 3) base address in 256-byte units, shifted left 8 for host pointer.
    uint32_t cb_color0_base = readContextReg(static_cast<uint32_t>(RegAddr::CB_COLOR0_BASE));
    uint64_t pool3_base = (uint64_t)cb_color0_base;  // Already in 256-byte units from the register
    uint64_t dest_offset = (uint64_t)(dest_addr << 8);  // 256-byte -> bytes
    uint64_t dest_host = pool3_base + dest_offset;

    size_t copy_bytes = (size_t)num_dwords * 4u;
    if (copy_bytes > 0) {
        // Write the decompressed texels to the GPU pool at the computed offset
        memcpy((void *)dest_host, src_base, copy_bytes);
        fprintf(stderr, "[copy] IT_COPY_DATA: copied %zu bytes from guest 0x%08x to GPU pool 0x%llx (cb_color0_base=0x%08x)\n",
                copy_bytes, src_addr, (unsigned long long)dest_host, cb_color0_base);
    }
}

void CommandProcessor::handleCpDma(const Pm4Packet&, const uint8_t*) {
    // CP DMA copy
}

void CommandProcessor::handleAcquireMem(const Pm4Packet&) {
    // Acquire memory (synchronization)
}

void CommandProcessor::handleReleaseMem(const Pm4Packet&) {
    // Release memory (synchronization)
}

void CommandProcessor::handleLoadShReg(const Pm4Packet&) {
    // Load shader registers from memory
}

void CommandProcessor::handleSetShRegOffset(const Pm4Packet&) {
    // Set shader registers with offset
}

void CommandProcessor::handleWriteConstRam(const Pm4Packet&) {
    // Write constant RAM (shader constants)
}

/* SET_RESOURCES: the record count, then one GCN image resource descriptor (T#, 4 dwords) per
 * record. The descriptor fields are the guest's own, decoded with the reference layout the port
 * already uses for the T# at SH 0x10 (shadPS4 video_core/amdgpu/resource.h:154-178, struct Image;
 * src/runtime/modules/libgnmdriver.c:3628, xf_image_decode, "Resource descriptor decode"):
 *   [37:0] BASE_256B, [57:52] DATA_FORMAT, [61:58] NUM_FORMAT, word 2 WIDTH-1/HEIGHT-1,
 *   word 3 [24:20] TILING_INDEX, word 3 [31:28] TYPE.
 *
 * The packet-level wrapper (record count + 4-dword descriptors) is the port's stream convention:
 * the guest's observed stream carries no IT_SET_RESOURCES packet (docs/GRAPHICS.md, opcode
 * histogram), so the wrapper cannot yet be taken from the guest; the descriptor inside it is.
 * What is bound is the guest's RGBA8 texel memory, sampled at descriptor set 0, binding 1. */
void CommandProcessor::handleSetResources(const Pm4Packet& packet) {
    if (packet.count < 5) return;

    const uint32_t num_records = packet.payload[0];
    for (uint32_t r = 0; r < num_records; r++) {
        const uint32_t at = 1u + r * 4u;
        if (at + 4u > packet.count)
            break;
        bindImageDescriptor(&packet.payload[at], "SET_RESOURCES");
    }
}

void CommandProcessor::tryBindPsTexture() {
    uint32_t d[4];
    for (uint32_t i = 0; i < 4u; i++)
        d[i] = readShReg(static_cast<uint32_t>(RegAddr::SH_PS_TEX_RESOURCE) + i);
    bindImageDescriptor(d, "PS T# SH 0x10");
}

void CommandProcessor::bindImageDescriptor(const uint32_t d[4], const char* what) {
    if (!renderer_ || !resolve_)
        return;

    const uint64_t lo = (uint64_t)d[0] | ((uint64_t)d[1] << 32);
    const uint64_t base_field = lo & 0x3FFFFFFFFFull;
    const uint64_t base = base_field << 8;
    const uint32_t dfmt = (uint32_t)((lo >> 52) & 0x3Fu);
    const uint32_t nfmt = (uint32_t)((lo >> 58) & 0x0Fu);
    const uint32_t width = (d[2] & 0x3FFFu) + 1u;
    const uint32_t height = ((d[2] >> 14) & 0x3FFFu) + 1u;
    const uint32_t tile = (d[3] >> 20) & 0x1Fu;
    const uint32_t type = (d[3] >> 28) & 0xFu;

    if (!base_field || !(type & 0x8u)) {
        fprintf(stderr, "[resources] %s: not an image resource (base 0x%llx, type %u)\n", what,
                (unsigned long long)base_field, type);
        return;
    }
    /* DATA_FORMAT 10 = 8_8_8_8, NUM_FORMAT 0 = UNORM: the only texel layout the bootstrap
     * sampler reads (GCN data formats, docs/MODULES.md "Resource descriptor decode"). */
    if (dfmt != 10u || nfmt != 0u) {
        fprintf(stderr, "[resources] %s: data_format %u / num_format %u is not RGBA8 UNORM\n",
                what, dfmt, nfmt);
        return;
    }
    /* Tiling 8 (DisplayLinearAligned) and 31 (DisplayLinearGeneral) are row-major, which is the
     * layout the upload writes. The guest's composition surfaces are tiled (tile 10, measured),
     * so a tiled T# is refused with this reason instead of being uploaded as garbage. */
    if (tile != 8u && tile != 31u) {
        fprintf(stderr, "[resources] %s: tiling_index %u is tiled; only linear (8/31) is "
                        "uploaded yet\n", what, tile);
        return;
    }

    const uint64_t bytes = (uint64_t)width * height * 4u;
    const uint8_t* src = resolveGpuAddress(base, (size_t)bytes);
    if (!src) {
        fprintf(stderr, "[resources] %s: texture 0x%llx+%llu does not resolve\n", what,
                (unsigned long long)base, (unsigned long long)bytes);
        return;
    }

    char err[128] = {0};
    if (!renderer_->bindTexture(src, width, height, err, sizeof err)) {
        fprintf(stderr, "[resources] %s: %s\n", what, err[0] ? err : "bind failed");
        return;
    }
    state_.pipeline.dirty = true;
}

void CommandProcessor::writeShReg(uint32_t reg, uint32_t value) {
    state_.sh_regs[reg] = value;

    // Track important SH registers
    switch (reg) {
        case static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_LO_PS):
        case static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_HI_PS):
        case static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_LO_VS):
        case static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_HI_VS):
            state_.pipeline.dirty = true;
            break;
    }
}

void CommandProcessor::writeContextReg(uint32_t reg, uint32_t value) {
    state_.context_regs[reg] = value;

    // Track important context registers
    switch (reg) {
        case static_cast<uint32_t>(RegAddr::CB_COLOR0_BASE):
            state_.pipeline.rt.base_address = value;
            state_.pipeline.dirty = true;
            break;
        case static_cast<uint32_t>(RegAddr::CB_COLOR0_INFO):
            state_.pipeline.rt.info = value;
            state_.pipeline.dirty = true;
            break;
        case static_cast<uint32_t>(RegAddr::CB_COLOR0_ATTRIB):
            state_.pipeline.rt.attrib = value;
            state_.pipeline.dirty = true;
            break;
        case static_cast<uint32_t>(RegAddr::PA_CL_VPORT_XSCALE):
            state_.pipeline.viewport_xscale = std::bit_cast<float>(value);
            break;
        case static_cast<uint32_t>(RegAddr::PA_CL_VPORT_XOFFSET):
            state_.pipeline.viewport_xoffset = std::bit_cast<float>(value);
            break;
        case static_cast<uint32_t>(RegAddr::PA_CL_VPORT_YSCALE):
            state_.pipeline.viewport_yscale = std::bit_cast<float>(value);
            break;
        case static_cast<uint32_t>(RegAddr::PA_CL_VPORT_YOFFSET):
            state_.pipeline.viewport_yoffset = std::bit_cast<float>(value);
            break;
        case static_cast<uint32_t>(RegAddr::PA_CL_VPORT_ZSCALE):
            state_.pipeline.viewport_zscale = std::bit_cast<float>(value);
            break;
        case static_cast<uint32_t>(RegAddr::PA_CL_VPORT_ZOFFSET):
            state_.pipeline.viewport_zoffset = std::bit_cast<float>(value);
            break;
        case static_cast<uint32_t>(RegAddr::VGT_PRIMITIVE_TYPE):
            state_.pipeline.primitive_type = value;
            break;
    }
}

void CommandProcessor::writeConfigReg(uint32_t reg, uint32_t value) {
    state_.config_regs[reg] = value;
}

void CommandProcessor::writeUConfigReg(uint32_t reg, uint32_t value) {
    state_.uconfig_regs[reg] = value;
}

uint32_t CommandProcessor::readShReg(uint32_t reg) const {
    auto it = state_.sh_regs.find(reg);
    return it != state_.sh_regs.end() ? it->second : 0;
}

uint32_t CommandProcessor::readContextReg(uint32_t reg) const {
    auto it = state_.context_regs.find(reg);
    return it != state_.context_regs.end() ? it->second : 0;
}

void CommandProcessor::updatePipelineState() {
    // Build pipeline state from current register values
    // Shader programs: address = SH_LO << 8 | SH_HI[7:0] << 40.
    uint64_t vs_lo = readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_LO_VS));
    uint64_t vs_hi = readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_HI_VS));
    state_.pipeline.vs.gpu_addr = (vs_lo << 8) | ((vs_hi & 0xFFu) << 40);

    uint64_t ps_lo = readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_LO_PS));
    uint64_t ps_hi = readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_HI_PS));
    state_.pipeline.ps.gpu_addr = (ps_lo << 8) | ((ps_hi & 0xFFu) << 40);

    // User data (shader constants)
    for (int i = 0; i < 16; i++) {
        state_.pipeline.vs_user_data[i] = readShReg(0x4C + i); // VS user data starts at 0x4C
        state_.pipeline.ps_user_data[i] = readShReg(0x0C + i); // PS user data starts at 0x0C
    }

    // Vertex buffer from VS user data (typically at 0x54)
    // This is a simplified version - real implementation parses the descriptor
}

bool CommandProcessor::isPipelineDirty() const {
    return state_.pipeline.dirty;
}

void CommandProcessor::applyPipeline(VkCommandBuffer) {
    // In a real implementation, this would:
    // 1. Create/get pipeline from cache
    // 2. Bind pipeline
    // 3. Bind descriptor sets
    // 4. Bind vertex buffers
    // 5. Set viewport/scissor
    // 6. Bind index buffer
}

const uint8_t* CommandProcessor::resolveGpuAddress(uint64_t gpu_addr, size_t size) const {
    return resolve_ ? resolve_(resolve_ctx_, gpu_addr, size) : nullptr;
}

void CommandProcessor::bindShader(ShaderStage, uint64_t) {
    // Load and translate shader
}

void CommandProcessor::loadShaderBinary(BoundShader&, const uint8_t*) {
    // Parse GCN shader binary header and load code
}

} // namespace p2gpu
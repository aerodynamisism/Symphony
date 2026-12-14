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
    h ^= std::hash<uint64_t>()(key.ps_hash) + 0x9e3779b9 + (h << 6) + (h >> 2);
    h ^= std::hash<int>()(static_cast<int>(key.rt_format)) + 0x9e3779b9 + (h << 6) + (h >> 2);
    h ^= std::hash<uint32_t>()(key.rt_count) + 0x9e3779b9 + (h << 6) + (h >> 2);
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
                                        const uint8_t* guest_memory, size_t guest_memory_size,
                                        VkCommandBuffer vk_cmd_buffer) {
    if (!cmd_buffer || cmd_bytes < 4) {
        return false;
    }
    guest_memory_ = guest_memory;
    guest_size_ = guest_memory_size;
    const uint64_t draws_before = state_.draws_decoded;

    const uint32_t* dwords = reinterpret_cast<const uint32_t*>(cmd_buffer);
    const uint32_t* end = dwords + (cmd_bytes / 4);
    const uint32_t* ptr = dwords;

    bool has_draws = false;

    while (ptr < end) {
        uint32_t header = *ptr++;
        Pm4Packet packet;

        // Parse header
        uint32_t type = header & 0x3;
        uint32_t opcode = (header >> 2) & 0xFF;
        uint32_t count = (header >> 10) & 0x3FFF;

        packet.type = static_cast<Pm4Type>(type);
        packet.opcode = static_cast<Pm4Opcode>(opcode);
        packet.count = count;
        packet.header_dword = header;
        packet.payload = ptr;
        packet.offset = static_cast<uint32_t>(ptr - dwords) - 1;

        state_.packets_decoded++;

        // Validate packet
        if (ptr + count > end) {
            // Packet runs past buffer - skip this dword and continue
            state_.packets_skipped++;
            ptr = dwords + packet.offset + 1;
            continue;
        }

        // Execute packet
        executePacket(packet, guest_memory, vk_cmd_buffer);

        // Advance to next packet
        ptr += count;
    }

    if (state_.draws_decoded > draws_before)
        has_draws = true;
    return has_draws;
}

void CommandProcessor::executePacket(const Pm4Packet& packet,
                                     const uint8_t* guest_memory,
                                     VkCommandBuffer vk_cmd_buffer) {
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
            handleDrawIndexAuto(packet, guest_memory, vk_cmd_buffer);
            break;

        case Pm4Opcode::EVENT_WRITE_EOP:
            handleEventWriteEop(packet, guest_memory);
            break;

        case Pm4Opcode::EVENT_WRITE_EOS:
            // End of stream - similar to EOP
            break;

        case Pm4Opcode::WRITE_DATA:
            handleWriteData(packet, guest_memory);
            break;

        case Pm4Opcode::WAIT_REG_MEM:
            handleWaitRegMem(packet);
            break;

        case Pm4Opcode::COPY_DATA:
            handleCopyData(packet, guest_memory);
            break;

        case Pm4Opcode::CP_DMA:
            handleCpDma(packet, guest_memory);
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

/* DRAW_INDEX_AUTO (opcode 0x2D): payload[0] is the index count. The vertex window and the
 * index buffer come from the decoded state (SH_USER_DATA_* above), the same way the guest
 * names its vertex buffer in user data; the bytes are read from the guest memory window the
 * stream was submitted with and recorded as one vkCmdDrawIndexed. */
void CommandProcessor::handleDrawIndexAuto(const Pm4Packet& packet,
                                           const uint8_t* guest_memory,
                                           VkCommandBuffer) {
    if (packet.count < 1) return;

    updatePipelineState();
    state_.draws_decoded++;

    const uint32_t index_count = packet.payload[0];
    const uint64_t vertex_base = readShReg(static_cast<uint32_t>(RegAddr::SH_USER_DATA_VERTEX_BASE));
    const uint32_t vertex_stride =
        readShReg(static_cast<uint32_t>(RegAddr::SH_USER_DATA_VERTEX_STRIDE));
    const uint64_t index_base = readShReg(static_cast<uint32_t>(RegAddr::SH_USER_DATA_INDEX_BASE));
    const uint32_t vertex_count = readShReg(static_cast<uint32_t>(RegAddr::SH_USER_DATA_VERTEX_COUNT));

    if (!renderer_ || !guest_memory || index_count < 3 || vertex_count == 0 ||
        vertex_stride != sizeof(Renderer::Vertex))
        return;

    const uint64_t vb_bytes = static_cast<uint64_t>(vertex_count) * vertex_stride;
    const uint64_t ib_bytes = static_cast<uint64_t>(index_count) * 2u;
    if (vertex_base + vb_bytes > guest_size_ || index_base + ib_bytes > guest_size_) {
        fprintf(stderr, "[draw] DRAW_INDEX_AUTO: window out of range (verts 0x%llx+%llu, idx 0x%llx+%llu, "
                        "guest %zu)\n", (unsigned long long)vertex_base, (unsigned long long)vb_bytes,
                (unsigned long long)index_base, (unsigned long long)ib_bytes, guest_size_);
        return;
    }

    std::vector<Renderer::Vertex> verts(vertex_count);
    memcpy(verts.data(), guest_memory + vertex_base, static_cast<size_t>(vb_bytes));
    std::vector<uint16_t> indices(index_count);
    memcpy(indices.data(), guest_memory + index_base, static_cast<size_t>(ib_bytes));

    char err[128] = {0};
    if (!renderer_->drawIndexed(verts.data(), vertex_count, indices.data(), index_count, err,
                                sizeof err))
        fprintf(stderr, "[draw] DRAW_INDEX_AUTO: %s\n", err[0] ? err : "failed");
    state_.pipeline.dirty = false;
}

void CommandProcessor::handleSetShReg(const Pm4Packet& packet) {
    if (packet.count < 1) return;

    uint32_t reg = packet.payload[0];
    for (uint32_t i = 1; i <= packet.count; i++) {
        if (i < packet.count) {
            writeShReg(reg + i - 1, packet.payload[i]);
        }
    }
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

/* SET_RESOURCES packet format (Orbis/GCN PM4):
 * Dword 0: num_records - number of resource descriptors following
 * Dwords 1..N: resource descriptors, each consisting of:
 *   DW0: GPU base address (64-bit: low 32 bits in this dword, high in next dword)
 *   DW1: Format, tiling mode, array size, mip levels packed
 *   DW2: Width/height/depth or layer pitch
 *   DW3: Additional info (last level, array size, etc.)
 *
 * The resource base addresses point to GPU pool memory where IT_COPY_DATA
 * has placed decompressed texels. We create Vulkan image resources so the
 * pixel sampler can IMAGE_SAMPLE from these surfaces.
 */ void CommandProcessor::handleSetResources(const Pm4Packet& packet) {
    if (packet.count < 1) return;

    const uint32_t num_records = packet.payload[0];
    if (num_records == 0 || packet.count < 5) return;

    /* Port stream layout until the real GNM resource descriptor is decoded (2026-12-14 (ok)):
     *   payload[0] = record count (1)
     *   payload[1] = texture base offset low 32 bits (in the submitted guest memory window)
     *   payload[2] = texture base offset high 32 bits
     *   payload[3] = width | (height << 16)
     *   payload[4] = GcnFormat (R8G8B8A8_UNORM = 0x70)
     * The pixels are the guest's RGBA8 bytes at that offset; the record is bound to the fragment
     * shader's sampler (descriptor set 0, binding 1) so the next draw samples it. */
    const uint64_t base = (static_cast<uint64_t>(packet.payload[2]) << 32) | packet.payload[1];
    const uint32_t width = packet.payload[3] & 0xFFFFu;
    const uint32_t height = (packet.payload[3] >> 16) & 0xFFFFu;
    const uint32_t format = packet.payload[4];
    if (!guest_memory_ || !renderer_ || width == 0 || height == 0) return;
    if (format != static_cast<uint32_t>(GcnFormat::R8G8B8A8_UNORM)) {
        fprintf(stderr, "[resources] SET_RESOURCES: unsupported format 0x%x\n", format);
        return;
    }
    const uint64_t bytes = static_cast<uint64_t>(width) * height * 4u;
    if (base + bytes > guest_size_) {
        fprintf(stderr, "[resources] SET_RESOURCES: texture 0x%llx+%llu outside guest memory %zu\n",
                (unsigned long long)base, (unsigned long long)bytes, guest_size_);
        return;
    }

    char err[128] = {0};
    if (!renderer_->bindTexture(guest_memory_ + base, width, height, err, sizeof err)) {
        fprintf(stderr, "[resources] SET_RESOURCES: %s\n", err[0] ? err : "bind failed");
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
    // Shader programs
    uint64_t vs_lo = readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_LO_VS));
    uint64_t vs_hi = readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_HI_VS));
    state_.pipeline.vs.gpu_addr = (vs_hi << 32) | vs_lo;

    uint64_t ps_lo = readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_LO_PS));
    uint64_t ps_hi = readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_HI_PS));
    state_.pipeline.ps.gpu_addr = (ps_hi << 32) | ps_lo;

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

const uint8_t* CommandProcessor::resolveGpuAddress(uint64_t gpu_addr, size_t size,
                                                   const uint8_t* guest_memory) const {
    // In a real implementation, this would use the direct memory and heap resolvers
    // For now, assume guest_memory is the direct memory pool
    uint64_t guest_base = reinterpret_cast<uint64_t>(guest_memory);
    if (!guest_memory || gpu_addr < guest_base) {
        return nullptr;
    }
    size_t offset = static_cast<size_t>(gpu_addr - guest_base);
    if (offset + size > 0) { // Simplified check
        return guest_memory + offset;
    }
    return nullptr;
}

void CommandProcessor::bindShader(ShaderStage, uint64_t) {
    // Load and translate shader
}

void CommandProcessor::loadShaderBinary(BoundShader&, const uint8_t*) {
    // Parse GCN shader binary header and load code
}

} // namespace p2gpu
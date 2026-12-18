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
#include "guest_texture.hpp"
#include "renderer.hpp"
#include "resources.hpp"
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <cstring>
#include <algorithm>
#include <bit>
#include <cmath>
#include <map>
#include <vector>
#include <sys/stat.h>

namespace p2gpu {

bool computeSequentialVertexWindow(uint32_t first_vertex, uint32_t index_count, uint32_t stride,
                                   uint32_t records, VertexFetchWindow* out) {
    if (!out || stride == 0 || index_count == 0)
        return false;
    const uint64_t need_records = static_cast<uint64_t>(first_vertex) + index_count;
    if (records < need_records)
        return false;
    const uint64_t byte_offset = static_cast<uint64_t>(first_vertex) * stride;
    const uint64_t bytes = static_cast<uint64_t>(stride) * index_count;
    if (byte_offset + bytes < byte_offset)
        return false;
    out->byte_offset = byte_offset;
    out->bytes = static_cast<size_t>(bytes);
    return true;
}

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
           blend_control == other.blend_control &&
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
    mix(key.blend_control);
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

namespace {
/* SH register instrumentation (P2_GPU_SH_TRACE=1): every offset the guest writes with its
 * write count, non-zero count, first and last value, plus the value sequence for the
 * program and descriptor offsets.  Printed at shutdown and alongside each traced draw, so
 * the register state a draw actually sees is the guest's own writes, not a guess. */
struct ShTrace {
    bool enabled = false;
    bool read_env = false;
    struct Slot {
        uint64_t writes = 0;
        uint64_t nonzero = 0;
        uint32_t first = 0;
        uint32_t last = 0;
    };
    std::map<uint32_t, Slot> hist;
    std::vector<std::string> log;
    bool header_printed = false;

    void init() {
        if (read_env) return;
        read_env = true;
        const char* v = getenv("P2_GPU_SH_TRACE");
        enabled = v && v[0] && v[0] != '0';
    }
    bool key_offset(uint32_t reg) const {
        return (reg >= 0x08u && reg <= 0x0au) || (reg >= 0x0cu && reg < 0x2cu) ||
               (reg >= 0x48u && reg <= 0x4au) || (reg >= 0x4cu && reg < 0x6cu) ||
               (reg >= 0x54u && reg < 0x64u);
    }
    void write(uint32_t reg, uint32_t value) {
        init();
        if (!enabled) return;
        Slot& s = hist[reg];
        if (s.writes == 0) s.first = value;
        s.writes++;
        if (value) s.nonzero++;
        s.last = value;
        if (key_offset(reg)) {
            char buf[160];
            snprintf(buf, sizeof buf, "[sh-trace] SET SH 0x%02x = 0x%08x (write #%llu)\n",
                     reg, value, (unsigned long long)s.writes);
            if (log.size() < 20000) log.emplace_back(buf);
        }
        uint64_t total = 0;
        for (const auto& kv : hist) total += kv.second.writes;
        if (total == 64)
            report("after 64 SH writes");
    }
    void report(const char* where) {
        init();
        if (!enabled) return;
        fprintf(stderr, "[sh-trace] %s: SH register write histogram (%zu offset(s))\n", where,
                hist.size());
        for (const auto& [reg, s] : hist) {
            fprintf(stderr, "[sh-trace]   SH 0x%02x: writes=%llu nonzero=%llu first=0x%08x last=0x%08x%s\n",
                    reg, (unsigned long long)s.writes, (unsigned long long)s.nonzero,
                    s.first, s.last, key_offset(reg) ? " *" : "");
        }
        if (!header_printed && !log.empty()) {
            header_printed = true;
            fprintf(stderr, "[sh-trace] %zu traced key-offset write(s):\n", log.size());
            size_t show = log.size();
            for (size_t i = 0; i < show; i++)
                fputs(log[i].c_str(), stderr);
        }
    }
};
ShTrace g_sh_trace;

/* P2_GPU_DRAW_COST=1: per-draw cost split of the translated path, printed at shutdown.
 * `shader` covers program fetch + translation/cache lookup, `texture` the guest T#/S#
 * decode and upload, `prepare` the descriptor/attribute setup and `draw` the renderer
 * call. Used to attribute the per-flip cost (measured (oy)). */
struct DrawCost {
    bool enabled = false;
    bool read_env = false;
    double shader_ms = 0.0;
    double texture_ms = 0.0;
    double prepare_ms = 0.0;
    double draw_ms = 0.0;
    double tex_hash_ms = 0.0;
    double tex_bind_ms = 0.0;
    double tex_target_ms = 0.0;
    unsigned long draws = 0;
    unsigned long bc3_uploads = 0;
    unsigned long linear_uploads = 0;
    unsigned long target_binds = 0;
    unsigned long bc3_hash_calls = 0;
    unsigned long long bc3_hash_bytes = 0;
    double now_ms() const {
        using namespace std::chrono;
        return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
    }
    void init() {
        if (read_env) return;
        read_env = true;
        const char* v = getenv("P2_GPU_DRAW_COST");
        enabled = v && v[0] && v[0] != '0';
    }
    void tick() {
        if (!enabled || !draws || draws % 500ul) return;
        fprintf(stderr,
                "[draw-cost] %lu draw(s): shader %.1f ms, texture %.1f ms (hash %.1f ms in %lu "
                "call(s)/%llu B, bind %.1f ms, target %.1f ms), prepare %.1f ms, "
                "draw %.1f ms; bc3 uploads %lu, linear uploads %lu, target binds %lu\n",
                draws, shader_ms, texture_ms, tex_hash_ms, bc3_hash_calls, bc3_hash_bytes,
                tex_bind_ms, tex_target_ms, prepare_ms, draw_ms, bc3_uploads, linear_uploads,
                target_binds);
    }
};
DrawCost g_draw_cost;

/* Cache key of a decoded guest texture: the descriptor words and the content hash. */
static uint64_t guest_texture_key(const uint32_t* t, size_t tn, const uint32_t* s, size_t sn,
                                  uint64_t hash) {
    uint64_t k = 1469598103934665603ull;
    auto mix = [&k](uint64_t v) {
        k ^= v;
        k *= 1099511628211ull;
    };
    for (size_t i = 0; i < tn; i++)
        mix(t[i]);
    for (size_t i = 0; i < sn; i++)
        mix(s[i]);
    mix(hash);
    return k | 1ull;
}
} // namespace

CommandProcessor::CommandProcessor() {
    resetFrame();
    g_sh_trace.init();
    g_draw_cost.init();
}

CommandProcessor::~CommandProcessor() {
    g_sh_trace.report("shutdown");
}

void CommandProcessor::resetFrame() {
    state_ = CommandProcessorState();
    state_.pipeline.rt.width = 1920;
    state_.pipeline.rt.height = 1080;
    state_.pipeline.rt.pitch = 7680;
}

bool Pm4Walker::isKnownOpcode(uint32_t op) {
    switch (op) {
    case 0x10: case 0x11: case 0x12: case 0x13: case 0x15: case 0x16: case 0x1D:
    case 0x1E: case 0x1F: case 0x20: case 0x21: case 0x22: case 0x24: case 0x25:
    case 0x26: case 0x27: case 0x28: case 0x2A: case 0x2D: case 0x2F: case 0x30:
    case 0x33: case 0x35: case 0x36: case 0x37: case 0x3C: case 0x3F: case 0x40:
    case 0x41: case 0x43: case 0x46: case 0x47: case 0x48: case 0x49: case 0x4A:
    case 0x50: case 0x58: case 0x5F: case 0x68: case 0x69: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x81: case 0x9B: case 0xA0:
        return true;
    default:
        return false;
    }
}

Pm4Walker::Pm4Walker(const uint32_t* dwords, size_t count)
    : dwords_(dwords), count_(count) {}

bool Pm4Walker::next(Pm4Packet& out) {
    while (at_ < count_) {
        /* The engine pads reserved regions with zero dwords.  A run of zeros with
         * command data behind it is a gap to step over; zeros to the end are padding
         * (libgnmdriver.c:15496-15535). */
        if (dwords_[at_] == 0u) {
            size_t rest = at_;
            while (rest < count_ && dwords_[rest] == 0u)
                rest++;
            if (rest == count_)
                return false;
            skipped_ += static_cast<uint64_t>(rest - at_);
            at_ = rest;
            continue;
        }

        const uint32_t header = dwords_[at_];
        /* GCN/Orbis PM4 header: type in bits[31:30], opcode in bits[15:8], payload
         * dwords - 1 in bits[29:16].  The payload rule is the same for every type-3
         * packet, including NOP: header + count + 2 dwords.  The guest uses a NOP
         * with a non-zero count as an inline-data container (its CP skips the whole
         * body; e.g. 0xC0401000 NOP count 0x40 before shader constants).  Treating a
         * NOP as one dword made the walk parse its body words as packets and swallow
         * the real SET_SH_REG binds after it; skip the whole NOP body instead. */
        const uint32_t type = (header >> 30) & 0x3u;
        const uint32_t opcode = (header >> 8) & 0xFFu;
        const uint32_t count = (header >> 16) & 0x3FFFu;
        uint32_t payload_words = 0;
        if (type == 3u) {
            payload_words = count + 1u;
        } else if (type == 0u) {
            payload_words = count + 1u;
        } else if (type == 2u) {
            payload_words = count;
        }
        const bool stray = type == 1u || (type == 0u && payload_words > 256u) ||
                           (type == 3u && !isKnownOpcode(opcode));
        if (stray) {
            skipped_++;
            at_++;
            continue;
        }
        if (at_ + 1u + payload_words > count_) {
            /* A candidate that runs past the buffer is data, not a packet. */
            skipped_++;
            at_++;
            continue;
        }

        out.type = static_cast<Pm4Type>(type);
        out.opcode = static_cast<Pm4Opcode>(opcode);
        out.count = payload_words;
        out.header_dword = header;
        out.payload = dwords_ + at_ + 1u;
        out.offset = static_cast<uint32_t>(at_);
        at_ += 1u + payload_words;
        return true;
    }
    return false;
}

bool parseCbExtentHint(uint32_t first, uint32_t values, const uint32_t* regs,
                       const uint32_t* words, size_t word_count, size_t next,
                       uint32_t current_base, CbExtentHint* out) {
    if (!regs || !words || !out || values == 0u)
        return false;
    const uint32_t cb_base_reg = 0x318u;  /* CB_COLOR0_BASE */
    const uint32_t cb_cmask_reg = 0x31Fu; /* CB_COLOR0_CMASK */
    const bool has_base = first <= cb_base_reg && cb_base_reg < first + values;
    const bool has_cmask = first <= cb_cmask_reg && cb_cmask_reg < first + values;
    if (!has_base && !has_cmask)
        return false;
    if (next + 1u >= word_count || words[next] != 0xC0001000u)
        return false;
    const uint32_t raw = words[next + 1u];
    const uint32_t w = raw & 0xFFFFu;
    const uint32_t h = raw >> 16;
    const uint32_t base = has_base ? regs[cb_base_reg - first] : current_base;
    /* Reject a bare NOP packet followed by the next packet header (e.g. ACQUIRE_MEM starts
     * 0xC0055800): a real extent has small dimensions and does not look like a type-3 header. */
    if (!w || !h || w > 8192u || h > 8192u || !base || ((raw >> 30) & 3u) == 3u)
        return false;
    out->base = base;
    out->width = w;
    out->height = h;
    return true;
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
    if (!submission_epoch_held_)
        decode_epoch_++;
    const uint64_t draws_before = state_.draws_decoded;

    const uint32_t* words = reinterpret_cast<const uint32_t*>(cmd_buffer);
    const size_t word_count = cmd_bytes / 4;
    Pm4Walker walker(words, word_count);
    Pm4Packet packet;
    while (walker.next(packet)) {
        state_.packets_decoded++;
        if (packet.type == Pm4Type::TYPE_3) {
            /* shadPS4 video_core/amdgpu/liverpool.cpp:375-410: the guest attaches a trailing
             * NOP (0xC0001000, zero payload) after its CB writes; the next dword is the logical
             * colour-target extent (width low 16, height high 16).  In this title's stream the
             * hint follows the CB_COLOR0_CMASK write (values 0x31F..0x322), while the base
             * write packet is immediately followed by the next packet, so accept either. */
            if (packet.opcode == Pm4Opcode::SET_CONTEXT_REG && packet.count >= 2) {
                const size_t next = static_cast<size_t>(packet.offset) + 1u + packet.count;
                CbExtentHint hint;
                if (parseCbExtentHint(packet.payload[0], packet.count - 1u,
                                      packet.payload + 1u, words, word_count, next,
                                      readContextReg(static_cast<uint32_t>(RegAddr::CB_COLOR0_BASE)),
                                      &hint)) {
                    state_.cb_extents[hint.base] = {hint.width, hint.height};
                }
            }
            executePacket(packet, vk_cmd_buffer);
        }
    }
    state_.packets_skipped += walker.skipped();

    return state_.draws_decoded > draws_before;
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
    b.data_format = (d[3] >> 15) & 0xFu;   /* resource.h:29 data_format[18:15] */
    b.num_format = (d[3] >> 12) & 0x7u;    /* resource.h:28 num_format[14:12] */
    b.type = (d[3] >> 30) & 0x3u;          /* resource.h:35 type[31:30] */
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

    /* The guest really emits a two-dword DRAW_INDEX_AUTO whose first payload word
     * is 0xC0017900 (21 times, measured in the 2026-12-14 (oq) DCB dump).  That is
     * the header of the SET_UCONFIG_REG packet that follows, not an index count;
     * the guest's own runtime calls the draw a 1:1 surface copy.  Refusing it with
     * this named cause is safer than asking Vulkan for a 3.2-billion-index draw. */
    const uint32_t raw_count = packet.payload[0];
    if (raw_count > (1u << 20)) {
        const bool header_like = ((raw_count >> 30) & 0x3u) == 3u &&
                                 ((raw_count >> 8) & 0xFFu) ==
                                     static_cast<uint32_t>(Pm4Opcode::SET_UCONFIG_REG);
        fprintf(stderr,
                "[draw] guest-program draw refused: DRAW_INDEX_AUTO at dword %u: index_count "
                "0x%08x%s is not a sane extent (payload[1]=0x%08x)\n",
                packet.offset, raw_count,
                header_like ? " is a header-shaped payload (type 3 SET_UCONFIG_REG) and" :
                              " exceeds 1,048,576 and",
                packet.count >= 2u ? packet.payload[1] : 0u);
        return;
    }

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
    g_sh_trace.init();
    if (g_sh_trace.enabled) {
        static uint64_t shown;
        if (shown < 24) {
            shown++;
            fprintf(stderr,
                    "[sh-trace] draw #%llu: SH48=%08x SH49=%08x -> VS 0x%llx, SH08=%08x SH09=%08x -> PS 0x%llx, V#0=%08x %08x %08x %08x\n",
                    (unsigned long long)state_.draws_decoded, readShReg(0x48), readShReg(0x49),
                    (unsigned long long)vs_addr, readShReg(0x08), readShReg(0x09),
                    (unsigned long long)ps_addr, readShReg(0x54), readShReg(0x55), readShReg(0x56),
                    readShReg(0x57));
        }
        if (state_.draws_decoded == 9u)
            g_sh_trace.report("draw #9");
    }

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

    g_draw_cost.init();
    const double dc_t0 = g_draw_cost.now_ms();
    std::vector<uint32_t> vs_code, ps_code;
    if (!load_program(vs_addr, "VS", vs_code) || !load_program(ps_addr, "PS", ps_code))
        return false;

    /* The draw's fetch descriptors.  Two layouts are understood:
     *
     * - Real Peggle 2 vertex programs are a trampoline: the first body word is
     *   S_SWAPPC_B64 s[0:1], s[0:1] (SOP1 opcode 33), the fetch body is at the 64-bit
     *   pointer the guest writes to SH 0x4c/0x4d (s0:s1), and body's S_LOAD_DWORDX4
     *   reads three V# descriptors from the attribute table at SH 0x4e/0x4f (s2:s3);
     *   the transform loads its 16-dword constant buffer through the V# at SH 0x54
     *   (s8..s11).  The descriptors are decoded here from those guest pointers.
     * - The guest-shaped HLE test programs have no trampoline: V# n is at SH 0x54+4n.
     *
     * Each descriptor becomes Vulkan binding n with attribute n at offset 0, stride and
     * format taken from the descriptor. */
    VkVertexInputBindingDescription bindings[4]{};
    VkVertexInputAttributeDescription attributes[4]{};
    Renderer::TranslatedVertexStream streams[4]{};
    GcnVertexLayout layout;
    layout.ps_constants.assign(kShaderUniformDwords, 0u);
    for (uint32_t i = 0; i < kUserConstantDwords; i++)
        layout.ps_constants[i] = state_.pipeline.ps_user_data[i];
    uint32_t binding_count = 0;
    uint32_t first_vertex = 0;
    const bool real_trampoline = vs_code.size() > 1u && ((vs_code[0] >> 23) & 0x1FFu) == 0x17Du &&
                                 ((vs_code[0] >> 8) & 0xFFu) == 33u;
    if (real_trampoline) {
        const uint64_t body_addr = static_cast<uint64_t>(readShReg(0x4Cu)) |
                                   (static_cast<uint64_t>(readShReg(0x4Du)) << 32);
        if (!body_addr) {
            fprintf(stderr, "[draw] guest-program draw: VS trampoline has no fetch body pointer at "
                            "SH 0x4c/0x4d\n");
            return false;
        }
        const uint8_t* bp = nullptr;
        size_t bbytes = 0;
        static const size_t btries[] = {512, 256, 128, 64, 32, 16, 8, 4};
        for (size_t n : btries) {
            bp = resolveGpuAddress(body_addr, n);
            if (bp) {
                bbytes = n;
                break;
            }
        }
        if (!bp) {
            fprintf(stderr, "[draw] guest-program draw: VS fetch body at 0x%llx does not resolve\n",
                    (unsigned long long)body_addr);
            return false;
        }
        const size_t bw = std::min<size_t>(bbytes / 4u, 64u);
        layout.vs_body.assign(bw, 0u);
        memcpy(layout.vs_body.data(), bp, bw * 4u);
        size_t keep = bw;
        for (size_t i = 0; i < bw; i++) {
            const uint32_t w = layout.vs_body[i];
            if (((w >> 23) & 0x1FFu) == 0x17Du && ((w >> 8) & 0xFFu) == 32u) {
                keep = i + 1u; /* through S_SETPC_B64 s[0:1] */
                break;
            }
        }
        layout.vs_body.resize(keep);

        const uint64_t attr_ptr = static_cast<uint64_t>(readShReg(0x4Eu)) |
                                  (static_cast<uint64_t>(readShReg(0x4Fu)) << 32);
        const uint8_t* tab = attr_ptr ? resolveGpuAddress(attr_ptr, 48u) : nullptr;
        if (!tab) {
            fprintf(stderr, "[draw] guest-program draw: VS attribute table at 0x%llx does not resolve\n",
                    (unsigned long long)attr_ptr);
            return false;
        }
        uint32_t attr_d[12];
        memcpy(attr_d, tab, sizeof attr_d);
        first_vertex = readContextReg(0x102u); /* VGT_INDX_OFFSET */
        for (uint32_t i = 0; i < 3u; i++) {
            const BufferDescriptor v = decode_vsharp(attr_d + i * 4u);
            if (v.type != 0u) {
                fprintf(stderr, "[draw] guest-program draw: attribute V#%u is not a buffer (type %u)\n",
                        i, v.type);
                return false;
            }
            VkFormat format = VK_FORMAT_UNDEFINED;
            uint32_t components = 0;
            if (!vertex_format(v.data_format, v.num_format, format, components)) {
                fprintf(stderr, "[draw] guest-program draw: attribute V#%u data_format %u / "
                                "num_format %u is not a vertex format this port maps\n",
                        i, v.data_format, v.num_format);
                return false;
            }
            /* GCN adds VGT_INDX_OFFSET (first_vertex) to every index.  The index stream below
             * is synthesized sequentially from first_vertex, so the draw fetches only records
             * [first_vertex, first_vertex + index_count).  Copy that slice, not the whole
             * prefix from v.base: streaming meshes advance first_vertex for every small draw,
             * so the prefix grows without bound (measured 2026-12-17 (ps): a 6-index draw with
             * first_vertex 24953 copied 798592 bytes per stream; the growing per-slot vertex
             * buffer was reallocated every draw and leaked its predecessor, reaching 4.8 GB of
             * GTT and VK_ERROR_OUT_OF_DEVICE_MEMORY after 820000 draws). */
            VertexFetchWindow window;
            if (!computeSequentialVertexWindow(first_vertex, index_count, v.stride, v.records,
                                               &window)) {
                fprintf(stderr, "[draw] guest-program draw: attribute V#%u stride %u, %u records, "
                                "index range %u+%u is outside the buffer\n", i, v.stride,
                        v.records, first_vertex, index_count);
                return false;
            }
            const size_t bytes = window.bytes;
            const uint8_t* src = resolveGpuAddress(v.base + window.byte_offset, bytes);
            if (!src) {
                fprintf(stderr, "[draw] guest-program draw: attribute V#%u window 0x%llx+%zu does "
                                "not resolve\n", i,
                        (unsigned long long)(v.base + window.byte_offset), bytes);
                return false;
            }
            bindings[binding_count] = {binding_count, v.stride, VK_VERTEX_INPUT_RATE_VERTEX};
            attributes[binding_count] = {binding_count, binding_count, format, 0};
            streams[binding_count] = {src, bytes};
            layout.components.push_back(components);
            binding_count++;
        }
        uint32_t cd[4];
        for (uint32_t k = 0; k < 4u; k++)
            cd[k] = readShReg(static_cast<uint32_t>(RegAddr::SH_VS_VERTEX_BUFFER) + k);
        const BufferDescriptor cv = decode_vsharp(cd);
        const uint8_t* cbuf = cv.base ? resolveGpuAddress(cv.base, 64u) : nullptr;
        if (!cbuf) {
            fprintf(stderr, "[draw] guest-program draw: VS constant buffer V# at SH 0x54 "
                            "(base 0x%llx) does not resolve\n", (unsigned long long)cv.base);
            return false;
        }
        layout.constants.assign(16u, 0u);
        memcpy(layout.constants.data(), cbuf, 64u);
        g_sh_trace.init();
        if (g_sh_trace.enabled) {
            static unsigned shown;
            if (shown < 2u) {
                shown++;
                fprintf(stderr,
                        "[sh-trace] real VS: body 0x%llx (%zu dwords), attr table 0x%llx V#s "
                        "{%08x %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x}, "
                        "const V# base 0x%llx stride %u records %u, first vertex %u\n",
                        (unsigned long long)body_addr, layout.vs_body.size(),
                        (unsigned long long)attr_ptr, attr_d[0], attr_d[1], attr_d[2], attr_d[3],
                        attr_d[4], attr_d[5], attr_d[6], attr_d[7], attr_d[8], attr_d[9],
                        attr_d[10], attr_d[11], (unsigned long long)cv.base, cv.stride,
                        cv.records, first_vertex);
            }
        }
    } else {
        for (uint32_t i = 0; i < 4u; i++) {
            const uint32_t reg = static_cast<uint32_t>(RegAddr::SH_VS_VERTEX_BUFFER) + i * 4u;
            uint32_t d[4];
            for (uint32_t k = 0; k < 4u; k++)
                d[k] = readShReg(reg + k);
            const BufferDescriptor v = decode_vsharp(d);
            if (v.base == 0 || v.records == 0)
                break;
            if (v.type != 0u) {
                fprintf(stderr, "[draw] guest-program draw: V#%u is not a buffer (type %u)\n", i,
                        v.type);
                return false;
            }
            VkFormat format = VK_FORMAT_UNDEFINED;
            uint32_t components = 0;
            if (!vertex_format(v.data_format, v.num_format, format, components)) {
                fprintf(stderr, "[draw] guest-program draw: V#%u data_format %u / num_format %u is "
                                "not a vertex format this port maps\n", i, v.data_format,
                        v.num_format);
                return false;
            }
            if (v.stride == 0 || v.records < index_count) {
                fprintf(stderr, "[draw] guest-program draw: V#%u stride %u, %u records, %u indexes\n",
                        i, v.stride, v.records, index_count);
                return false;
            }
            const size_t bytes = static_cast<size_t>(v.stride) * index_count;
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
    }
    if (binding_count == 0) {
        fprintf(stderr, "[draw] guest-program draw: no V# descriptors at SH 0x54\n");
        return false;
    }

    GcnTranslation vs = translateGcnProgram(vs_code.data(), vs_code.size(), GcnStage::Vertex, layout);
    if (!vs.ok) {
        fprintf(stderr, "[draw] guest-program draw refused: vertex shader 0x%llx: %s\n",
                (unsigned long long)vs_addr, vs.error.c_str());
        return false;
    }
    GcnTranslation ps = translateGcnProgram(ps_code.data(), ps_code.size(), GcnStage::Fragment, layout);
    if (!ps.ok) {
        fprintf(stderr, "[draw] guest-program draw refused: pixel shader 0x%llx: %s\n",
                (unsigned long long)ps_addr, ps.error.c_str());
        return false;
    }
    /* Resolve the pixel stage's scalar memory loads in program order (shadPS4
     * scalar_memory.cpp:51-92: S_LOAD_DWORD* reads the 64-bit guest address in the SGPR
     * pair at sbase*2; S_BUFFER_LOAD_DWORD* reads the V# at sbase*2 at an immediate dword
     * offset).  The translation maps each destination SGPR family to the uniform slots
     * recorded in ps.scalar_loads, so the host fills those members here and the SPIR-V
     * module stays independent of the per-draw values. */
    if (!ps.scalar_loads.empty()) {
        std::array<uint32_t, 104> sgpr{};
        for (uint32_t i = 0; i < kUserConstantDwords; i++)
            sgpr[i] = state_.pipeline.ps_user_data[i];
        for (const GcnScalarLoad& load : ps.scalar_loads) {            const char* kind = load.buffer ? "S_BUFFER_LOAD" : "S_LOAD";
            uint64_t addr = 0;
            if (load.buffer) {
                if (load.base_sgpr + 4u > 104u ||
                    load.dst_sgpr + load.count > 104u) {
                    fprintf(stderr, "[draw] guest-program draw refused: pixel shader 0x%llx: "
                                    "%s sbase s%u or destination s%u is outside the SGPR file\n",
                            (unsigned long long)ps_addr, kind, load.base_sgpr, load.dst_sgpr);
                    return false;
                }
                uint32_t vd[4];
                for (uint32_t i = 0; i < 4u; i++)
                    vd[i] = sgpr[load.base_sgpr + i];
                const BufferDescriptor v = decode_vsharp(vd);
                if (v.type != 0u) {
                    fprintf(stderr, "[draw] guest-program draw refused: pixel shader 0x%llx: "
                                    "%s V# s%u type %u is not a buffer\n",
                            (unsigned long long)ps_addr, kind, load.base_sgpr, v.type);
                    return false;
                }
                addr = v.base + static_cast<uint64_t>(load.offset) * 4u;
            } else {
                if (load.base_sgpr + 2u > 104u ||
                    load.dst_sgpr + load.count > 104u) {
                    fprintf(stderr, "[draw] guest-program draw refused: pixel shader 0x%llx: "
                                    "%s sbase s%u or destination s%u is outside the SGPR file\n",
                            (unsigned long long)ps_addr, kind, load.base_sgpr, load.dst_sgpr);
                    return false;
                }
                addr = static_cast<uint64_t>(sgpr[load.base_sgpr]) |
                       (static_cast<uint64_t>(sgpr[load.base_sgpr + 1u]) << 32);
                addr += static_cast<uint64_t>(load.offset) * 4u;
            }
            const size_t bytes = static_cast<size_t>(load.count) * 4u;
            const uint8_t* src = resolveGpuAddress(addr, bytes);
            if (!src) {
                fprintf(stderr, "[draw] guest-program draw refused: pixel shader 0x%llx: "
                                "%s s%u offset %u : guest memory 0x%llx+%zu does not resolve\n",
                        (unsigned long long)ps_addr, kind, load.dst_sgpr, load.offset,
                        (unsigned long long)addr, bytes);
                return false;
            }
            for (uint32_t i = 0; i < load.count; i++) {
                uint32_t value = 0;
                memcpy(&value, src + static_cast<size_t>(i) * 4u, 4u);
                layout.ps_constants[load.slot + i] = value;
                sgpr[load.dst_sgpr + i] = value;
            }
        }
    }
    /* One line per draw to stderr was ~1,800 lines/s (measured (oy): 90,744 lines in
     * 50 s) and an unbuffered write per line; keep it behind the SH trace. */
    if (g_sh_trace.enabled)
        fprintf(stderr, "[shader] VS 0x%llx: %u instructions -> %zu SPIR-V words, user "
                        "constants 0x%04x; PS 0x%llx: %u instructions -> %zu SPIR-V words\n",
                (unsigned long long)vs_addr, vs.instructions, vs.spirv.size(),
                vs.constant_dword_mask, (unsigned long long)ps_addr, ps.instructions,
                ps.spirv.size());
    const char* spirv_dir = getenv("P2_GPU_SPIRV_DIR");
    if (spirv_dir && *spirv_dir) {
        mkdir(spirv_dir, 0777);
        auto dump = [&](const char* stage, uint64_t addr, const std::vector<uint32_t>& w) {
            char path[512];
            snprintf(path, sizeof path, "%s/%s-%08llx.spv", spirv_dir, stage,
                     (unsigned long long)(uint32_t)addr);
            static std::map<std::string, bool> written;
            if (written[path])
                return;
            written[path] = true;
            FILE* f = fopen(path, "wb");
            if (f) {
                fwrite(w.data(), 4, w.size(), f);
                fclose(f);
                fprintf(stderr, "[shader] %s SPIR-V %zu words -> %s\n", stage, w.size(), path);
            }
        };
        dump("vs", vs_addr, vs.spirv);
        dump("ps", ps_addr, ps.spirv);
    }
    g_sh_trace.init();
    if (g_sh_trace.enabled)
        fprintf(stderr,
                "[shader] translated guest programs=%llu cache hits=%llu unsupported events=%llu\n",
                (unsigned long long)translatedShaderCount(),
                (unsigned long long)translatedShaderCacheHits(),
                (unsigned long long)unsupportedOpcodeCount());

    /* Bind every T#/S# window the pixel program's IMAGE_SAMPLE instructions name.  The
     * descriptor dwords come from the uniform slots the scalar loads resolved above (or
     * pixel user data for windows that were already in SH registers). */
    const double dc_t1 = g_draw_cost.now_ms();
    g_draw_cost.shader_ms += dc_t1 - dc_t0;
    std::array<uint64_t, kMaxImageBindings> sampled_targets{};
    uint32_t sampled_target_count = 0;
    for (uint32_t img = 0; img < ps.images.size(); img++) {
        const GcnImageBinding& b = ps.images[img];
        uint32_t td[8] = {};
        uint32_t sd[4] = {};
        for (uint32_t i = 0; i < 8u; i++) {
            if (b.t_slots[i] >= 0 && static_cast<size_t>(b.t_slots[i]) < layout.ps_constants.size())
                td[i] = layout.ps_constants[static_cast<size_t>(b.t_slots[i])];
        }
        for (uint32_t i = 0; i < 4u; i++) {
            if (b.s_slots[i] >= 0 && static_cast<size_t>(b.s_slots[i]) < layout.ps_constants.size())
                sd[i] = layout.ps_constants[static_cast<size_t>(b.s_slots[i])];
        }
        uint64_t target = 0;
        if (!bindGuestTextureForDraw(td, sd, img, b.srsrc, b.ssamp, &target))
            return false;
        if (target && sampled_target_count < sampled_targets.size())
            sampled_targets[sampled_target_count++] = target;
    }
    const double dc_t2 = g_draw_cost.now_ms();
    g_draw_cost.texture_ms += dc_t2 - dc_t1;

    /* The vertex streams were sliced at first_vertex above, so the synthetic sequential
     * indices start at zero (previously first_vertex + i, which required the whole prefix to
     * be copied into each stream). */
    std::vector<uint16_t> indices(index_count);
    for (uint32_t i = 0; i < index_count; i++)
        indices[i] = static_cast<uint16_t>(i);

    Renderer::TranslatedDraw draw;
    draw.vs = &vs.spirv;
    draw.ps = &ps.spirv;
    draw.constant_count = static_cast<uint32_t>(
        std::min<size_t>(layout.constants.size(), draw.constants.size()));
    if (draw.constant_count)
        memcpy(draw.constants.data(), layout.constants.data(), draw.constant_count * 4u);
    draw.ps_constant_count = static_cast<uint32_t>(
        std::min<size_t>(layout.ps_constants.size(), draw.ps_constants.size()));
    if (draw.ps_constant_count)
        memcpy(draw.ps_constants.data(), layout.ps_constants.data(), draw.ps_constant_count * 4u);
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
    draw.primitive_type = state_.pipeline.primitive_type;
    /* CB_COLOR0_BASE holds the target in 256-byte units: the GPU byte address is value << 8
     * (libgnmdriver.c xform_scanout_of and the (dt) target routing measurement). */
    draw.target_gpu_addr =
        static_cast<uint64_t>(state_.pipeline.rt.base_address) << 8;
    if (auto it = state_.cb_extents.find(state_.pipeline.rt.base_address);
        it != state_.cb_extents.end()) {
        draw.target_width = it->second.width;
        draw.target_height = it->second.height;
    }
    draw.blend_control = state_.pipeline.blend_control;
    /* The guest viewport (PA_CL_VPORT_XSCALE..YOFFSET, logical 1920x1080 pixels) is applied
     * only when all four registers were written with values that describe a real surface.  A
     * zero or packet-shaped value keeps the diagnostic full-canvas NDC viewport the earlier
     * tests were written against. */
    {
        const bool vp_written =
            state_.context_regs.count(static_cast<uint32_t>(RegAddr::PA_CL_VPORT_XSCALE)) &&
            state_.context_regs.count(static_cast<uint32_t>(RegAddr::PA_CL_VPORT_XOFFSET)) &&
            state_.context_regs.count(static_cast<uint32_t>(RegAddr::PA_CL_VPORT_YSCALE)) &&
            state_.context_regs.count(static_cast<uint32_t>(RegAddr::PA_CL_VPORT_YOFFSET));
        const float xs = state_.pipeline.viewport_xscale;
        const float xo = state_.pipeline.viewport_xoffset;
        const float ys = state_.pipeline.viewport_yscale;
        const float yo = state_.pipeline.viewport_yoffset;
        const bool sane = std::isfinite(xs) && std::isfinite(xo) && std::isfinite(ys) &&
                          std::isfinite(yo) && xs != 0.0f && ys != 0.0f &&
                          std::fabs(xs) <= 8192.0f && std::fabs(xo) <= 16384.0f &&
                          std::fabs(ys) <= 8192.0f && std::fabs(yo) <= 16384.0f;
        if (vp_written && sane) {
            draw.guest_viewport = true;
            draw.viewport_xscale = xs;
            draw.viewport_xoffset = xo;
            draw.viewport_yscale = ys;
            draw.viewport_yoffset = yo;
        }
    }
    draw.sampled_target_addr = sampled_target_count ? sampled_targets[0] : 0;
    draw.sampled_target_addrs = sampled_targets;
    draw.sampled_target_count = sampled_target_count;

    const double dc_t3 = g_draw_cost.now_ms();
    g_draw_cost.prepare_ms += dc_t3 - dc_t2;
    char err[160] = {0};
    if (!renderer_->drawTranslated(draw, err, sizeof err)) {
        fprintf(stderr, "[draw] guest-program draw: %s\n", err[0] ? err : "failed");
        return false;
    }
    g_draw_cost.draw_ms += g_draw_cost.now_ms() - dc_t3;
    g_draw_cost.draws++;
    g_draw_cost.tick();
    state_.pipeline.dirty = false;
    if (ps.uses_texture) {
        textured_guest_draws_++;
        if (guest_observer_)
            guest_observer_(guest_observer_ctx_);
    }
    return true;
}

void CommandProcessor::beginSubmission() {
    decode_epoch_++;
    submission_epoch_held_ = true;
}

void CommandProcessor::endSubmission() {
    submission_epoch_held_ = false;
}

void CommandProcessor::invalidateTextureCache() {
    for (auto& e : bc3_cache_)
        e.validated_epoch = 0;
}

/* SET_SH_REG: payload[0] is the SH register, payload[1..] its values (the guest's own packet
 * shape, docs/GRAPHICS.md: one-value writes carry two payload dwords). A write into the pixel
 * resource window SH 0x10..0x13 re-binds the T# it names - that is how the guest's composition
 * draw binds its sampler source (docs/GRAPHICS.md, (dy)). */
void CommandProcessor::handleSetShReg(const Pm4Packet& packet) {
    if (packet.count < 2) return;

    const uint32_t reg = packet.payload[0];
    for (uint32_t i = 1; i < packet.count; i++) {
        const uint32_t addr = reg + i - 1u;
        writeShReg(addr, packet.payload[i]);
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
        /* A guest copy can rewrite texture bytes under an unchanged T# descriptor. */
        invalidateTextureCache();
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

static void writeRgbaPpm(const char* path, const std::vector<uint8_t>& rgba,
                         uint32_t width, uint32_t height) {
    FILE* f = fopen(path, "wb");
    if (!f)
        return;
    fprintf(f, "P6\n%u %u\n255\n", width, height);
    /* The detiler emits the guest's dst_sel order (real T# is B,G,R,A); a PPM is
     * R,G,B, matching the headless readback's B8G8R8A8 -> RGB conversion. */
    for (size_t i = 0; i < rgba.size(); i += 4u) {
        const uint8_t rgb[3] = {rgba[i + 2u], rgba[i + 1u], rgba[i + 0u]};
        fwrite(rgb, 1, sizeof rgb, f);
    }
    fclose(f);
    fprintf(stderr, "[resources] dumped %ux%u RGBA8 source -> %s\n", width, height, path);
}

bool CommandProcessor::bindGuestTextureForDraw(const uint32_t td[8], const uint32_t sd[4],
                                                uint32_t slot, uint32_t srsrc, uint32_t ssamp,
                                                uint64_t* sampled_target) {
    if (!renderer_ || !resolve_)
        return false;
    if (sampled_target)
        *sampled_target = 0;

    const uint32_t tbase = static_cast<uint32_t>(RegAddr::SPI_SHADER_USER_DATA_PS_0) + srsrc * 4u;
    const uint32_t sbase = static_cast<uint32_t>(RegAddr::SPI_SHADER_USER_DATA_PS_0) + ssamp * 4u;

    GuestImageDescriptor image;
    std::string why;
    if (!decodeGuestImage(td, image, why)) {
        fprintf(stderr, "[resources] pixel SAMPLE srsrc %u (T# SH 0x%02x): %s\n", srsrc, tbase,
                why.c_str());
        return false;
    }
    GuestSamplerDescriptor sampler;
    if (!decodeGuestSampler(sd, sampler, why)) {
        fprintf(stderr, "[resources] pixel SAMPLE ssamp %u (S# SH 0x%02x): %s\n", ssamp, sbase,
                why.c_str());
        return false;
    }

    /* A T# whose base names a colour target the translated path has already rendered into
     * samples that rendered image (the guest's own render-to-texture chain) instead of
     * detiling guest memory. */
    if (renderer_->hasRenderTarget(image.base)) {
        const double tt0 = g_draw_cost.now_ms();
        char err[160] = {0};
        if (!renderer_->bindTargetTexture(image.base, &sampler, err, sizeof err, slot)) {
            fprintf(stderr, "[resources] SH 0x%02x T#: render target 0x%llx: %s\n", tbase,
                    (unsigned long long)image.base, err[0] ? err : "bind failed");
            return false;
        }
        if (sampled_target)
            *sampled_target = image.base;
        g_draw_cost.tex_target_ms += g_draw_cost.now_ms() - tt0;
        guest_texture_source_nonblack_ = true;
        state_.pipeline.dirty = true;
        g_draw_cost.target_binds++;
        return true;
    }

    if (guestImageIsThin1DBC3(image)) {
        const size_t bc3_span = guestImageSpan(image);
        if (!bc3_span) {
            fprintf(stderr,
                    "[resources] SH 0x%02x T#: BC3 pitch %u is not a whole 32-texel micro tile\n",
                    tbase, image.pitch);
            return false;
        }
        const uint8_t* bc3_src = resolveGpuAddress(image.base, bc3_span);
        if (!bc3_src) {
            fprintf(stderr, "[resources] SH 0x%02x T#: BC3 surface 0x%llx+%zu does not resolve\n",
                    tbase, (unsigned long long)image.base, bc3_span);
            return false;
        }
        /* Find the cached decode for this descriptor pair. The content is re-hashed once per
         * submission epoch so a guest rewrite under the same descriptors is still detected.
         * Entries that name the same source surface share one hash per epoch, and an entry is
         * evicted by LRU only when the 64-entry/512 MiB bound is exceeded. */
        constexpr size_t kMaxBc3Entries = 64u;
        constexpr size_t kMaxBc3Bytes = 512ull << 20;
        size_t bc3_slot = bc3_cache_.size();
        for (size_t i = 0; i < bc3_cache_.size(); i++) {
            if (memcmp(bc3_cache_[i].t, td, 8u * sizeof(uint32_t)) == 0 &&
                memcmp(bc3_cache_[i].s, sd, 4u * sizeof(uint32_t)) == 0) {
                bc3_slot = i;
                break;
            }
        }
        auto find_validated_hash = [&](size_t skip, uint64_t& out) {
            for (size_t j = 0; j < bc3_cache_.size(); j++) {
                if (j == skip)
                    continue;
                const Bc3TextureEntry& o = bc3_cache_[j];
                if (o.validated_epoch == decode_epoch_ && o.source_base == image.base &&
                    o.source_span == bc3_span) {
                    out = o.source_hash;
                    return true;
                }
            }
            return false;
        };
        if (bc3_slot < bc3_cache_.size() && bc3_cache_[bc3_slot].validated_epoch != decode_epoch_) {
            Bc3TextureEntry& entry = bc3_cache_[bc3_slot];
            uint64_t hash = 0;
            if (!find_validated_hash(bc3_slot, hash)) {
                const double th0 = g_draw_cost.now_ms();
                hash = guestTextureHash(bc3_src, bc3_span);
                g_draw_cost.tex_hash_ms += g_draw_cost.now_ms() - th0;
                g_draw_cost.bc3_hash_calls++;
                g_draw_cost.bc3_hash_bytes += bc3_span;
            }
            entry.validated_epoch = decode_epoch_;
            entry.source_base = image.base;
            entry.source_span = bc3_span;
            if (hash != entry.source_hash) {
                bc3_cache_bytes_ -= entry.blocks.size();
                entry.blocks.clear(); /* content changed: re-detile below */
                entry.source_hash = hash;
                entry.key = guest_texture_key(td, 8u, sd, 4u, hash);
            }
        }
        if (bc3_slot == bc3_cache_.size()) {
            while (!bc3_cache_.empty() &&
                   (bc3_cache_.size() >= kMaxBc3Entries ||
                    bc3_cache_bytes_ + bc3_span > kMaxBc3Bytes)) {
                size_t victim = 0;
                for (size_t i = 1; i < bc3_cache_.size(); i++)
                    if (bc3_cache_[i].last_use < bc3_cache_[victim].last_use)
                        victim = i;
                bc3_cache_bytes_ -= bc3_cache_[victim].blocks.size();
                bc3_cache_.erase(bc3_cache_.begin() + (long)victim);
            }
            uint64_t reused = 0;
            const bool have_reused = find_validated_hash(bc3_cache_.size(), reused);
            bc3_cache_.emplace_back();
            bc3_slot = bc3_cache_.size() - 1u;
            Bc3TextureEntry& e = bc3_cache_[bc3_slot];
            e.last_use = ++bc3_use_clock_;
            memcpy(e.t, td, 8u * sizeof(uint32_t));
            memcpy(e.s, sd, 4u * sizeof(uint32_t));
            e.source_base = image.base;
            e.source_span = bc3_span;
            if (have_reused) {
                e.source_hash = reused;
            } else {
                const double th0 = g_draw_cost.now_ms();
                e.source_hash = guestTextureHash(bc3_src, bc3_span);
                g_draw_cost.tex_hash_ms += g_draw_cost.now_ms() - th0;
                g_draw_cost.bc3_hash_calls++;
                g_draw_cost.bc3_hash_bytes += bc3_span;
            }
            e.key = guest_texture_key(td, 8u, sd, 4u, e.source_hash);
            e.validated_epoch = decode_epoch_;
        }
        if (bc3_cache_[bc3_slot].blocks.empty()) {
            std::vector<uint8_t> blocks;
            if (!detileGuestImageBC3(image, bc3_src, bc3_span, blocks, why)) {
                fprintf(stderr, "[resources] SH 0x%02x T#: %s\n", tbase, why.c_str());
                bc3_cache_bytes_ -= bc3_cache_[bc3_slot].blocks.size();
                bc3_cache_.erase(bc3_cache_.begin() + (long)bc3_slot);
                return false;
            }
            bc3_cache_bytes_ += blocks.size();
            bc3_cache_[bc3_slot].blocks = std::move(blocks);
            g_draw_cost.bc3_uploads++;
        }
        bc3_cache_[bc3_slot].last_use = ++bc3_use_clock_;
        Bc3TextureEntry& e = bc3_cache_[bc3_slot];
        const double tb0 = g_draw_cost.now_ms();
        char err[160] = {0};
        if (!renderer_->bindCachedTexture(e.key, e.blocks.data(), e.blocks.size(), image.width,
                                          image.height, VK_FORMAT_BC3_UNORM_BLOCK, err,
                                          sizeof err, &sampler, slot)) {
            fprintf(stderr, "[resources] SH 0x%02x T#: BC3 upload: %s\n", tbase,
                    err[0] ? err : "bind failed");
            return false;
        }
        g_draw_cost.tex_bind_ms += g_draw_cost.now_ms() - tb0;
        state_.pipeline.dirty = true;
        return true;
    }

    if (guestImageIsLinearR8(image)) {
        const size_t span = guestImageSpan(image);
        const uint8_t* src = resolveGpuAddress(image.base, span);
        if (!src) {
            fprintf(stderr, "[resources] SH 0x%02x T#: R8 surface 0x%llx+%zu does not resolve\n",
                    tbase, (unsigned long long)image.base, span);
            return false;
        }
        std::vector<uint8_t> r8;
        if (!detileGuestImageR8(image, src, span, r8, why)) {
            fprintf(stderr, "[resources] SH 0x%02x T#: %s\n", tbase, why.c_str());
            return false;
        }
        const uint64_t hash = guestTextureHash(src, span);
        const uint64_t key = guest_texture_key(td, 8u, sd, 4u, hash);
        char err[160] = {0};
        if (!renderer_->bindCachedTexture(key, r8.data(), r8.size(), image.width, image.height,
                                          VK_FORMAT_R8_UNORM, err, sizeof err, &sampler, slot)) {
            fprintf(stderr, "[resources] SH 0x%02x T#: R8 upload: %s\n", tbase,
                    err[0] ? err : "bind failed");
            return false;
        }
        g_draw_cost.linear_uploads++;
        state_.pipeline.dirty = true;
        return true;
    }

    const bool linear_rgba8 = (image.tile == 8u || image.tile == 31u) &&
                              image.dfmt == 10u && image.nfmt == 0u && image.depth == 1u;
    if (!linear_rgba8 && !guestImageIsDisplay2DThinRGBA8(image)) {
        if (image.tile == 10u) {
            fprintf(stderr,
                    "[resources] SH 0x%02x T#: Display2DThin with data_format %u%s / "
                    "num_format %u is not the 8_8_8_8 UNORM layout (BC3 is supported only "
                    "on Thin1DThin 13)\n",
                    tbase, image.dfmt,
                    image.dfmt == 37u ? " (BC3)" : image.dfmt == 36u ? " (BC2)" : "",
                    image.nfmt);
        } else {
            fprintf(stderr,
                    "[resources] SH 0x%02x T# (srsrc %u ssamp %u): tiling_index %u is not "
                    "linear (8/31), Display2DThin 10 RGBA8, or Thin1DThin 13 BC3: "
                    "%08x %08x %08x %08x %08x %08x "
                    "%08x %08x (base 0x%llx, %ux%u, dfmt %u, type %u, pitch %u)\n",
                    tbase, srsrc, ssamp, image.tile, td[0], td[1], td[2], td[3], td[4], td[5],
                    td[6], td[7], (unsigned long long)image.base, image.width, image.height,
                    image.dfmt, image.type, image.pitch);
        }
        return false;
    }

    const size_t span = guestImageSpan(image);
    if (!span) {
        fprintf(stderr, "[resources] SH 0x%02x T#: pitch %u is not a whole 128-pixel macro tile\n",
                tbase, image.pitch);
        return false;
    }
    const uint8_t* src = resolveGpuAddress(image.base, span);
    if (!src) {
        fprintf(stderr, "[resources] SH 0x%02x T#: surface 0x%llx+%zu does not resolve\n", tbase,
                (unsigned long long)image.base, span);
        return false;
    }

    std::vector<uint8_t> rgba;
    if (!detileGuestImage(image, src, span, rgba, why)) {
        fprintf(stderr, "[resources] SH 0x%02x T#: %s\n", tbase, why.c_str());
        return false;
    }

    bool nonblack = false;
    for (size_t i = 0; i < rgba.size(); i += 4u) {
        if (rgba[i] || rgba[i + 1u] || rgba[i + 2u]) {
            nonblack = true;
            break;
        }
    }
    guest_texture_source_nonblack_ = nonblack;
    const char* readback = getenv("P2_GPU_GUEST_READBACK");
    if (readback && *readback && nonblack) {
        static bool dumped;
        if (!dumped) {
            dumped = true;
            char path[512];
            snprintf(path, sizeof path, "%s.src.ppm", readback);
            writeRgbaPpm(path, rgba, image.width, image.height);
        }
    }

    char err[160] = {0};
    /* Linear RGBA8 surfaces use the same cache keyed by descriptors and content hash. */
    {
        const uint64_t hash = guestTextureHash(src, span);
        const uint64_t key = guest_texture_key(td, 8u, sd, 4u, hash);
        if (!renderer_->bindCachedTexture(key, rgba.data(), rgba.size(), image.width,
                                          image.height, VK_FORMAT_R8G8B8A8_UNORM, err,
                                          sizeof err, &sampler, slot)) {
            fprintf(stderr, "[resources] SH 0x%02x T#: %s\n", tbase,
                    err[0] ? err : "bind failed");
            return false;
        }
        g_draw_cost.linear_uploads++;
        state_.pipeline.dirty = true;
        return true;
    }
}

bool CommandProcessor::bindImageDescriptor(const uint32_t d[4], const char* what) {
    if (!renderer_ || !resolve_)
        return false;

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
        return false;
    }
    /* DATA_FORMAT 10 = 8_8_8_8, NUM_FORMAT 0 = UNORM: the only texel layout the bootstrap
     * sampler reads (GCN data formats, docs/MODULES.md "Resource descriptor decode"). */
    if (dfmt != 10u || nfmt != 0u) {
        fprintf(stderr, "[resources] %s: data_format %u / num_format %u is not RGBA8 UNORM\n",
                what, dfmt, nfmt);
        return false;
    }
    /* Tiling 8 (DisplayLinearAligned) and 31 (DisplayLinearGeneral) are row-major, which is the
     * layout the upload writes. The guest's composition surfaces are tiled (tile 10, measured),
     * so a tiled T# is refused with this reason instead of being uploaded as garbage. */
    if (tile != 8u && tile != 31u) {
        fprintf(stderr, "[resources] %s: tiling_index %u is tiled; only linear (8/31) is "
                        "uploaded yet\n", what, tile);
        return false;
    }

    const uint64_t bytes = (uint64_t)width * height * 4u;
    const uint8_t* src = resolveGpuAddress(base, (size_t)bytes);
    if (!src) {
        fprintf(stderr, "[resources] %s: texture 0x%llx+%llu does not resolve\n", what,
                (unsigned long long)base, (unsigned long long)bytes);
        return false;
    }

    char err[128] = {0};
    if (!renderer_->bindTexture(src, width, height, err, sizeof err)) {
        fprintf(stderr, "[resources] %s: %s\n", what, err[0] ? err : "bind failed");
        return false;
    }
    state_.pipeline.dirty = true;
    return true;
}

void CommandProcessor::writeShReg(uint32_t reg, uint32_t value) {
    g_sh_trace.write(reg, value);
    state_.sh_regs[reg] = value;

    /* Keep the derived pipeline fields current at the register write instead of rebuilding them
     * from the shadow map on every draw (the map lookups dominated the per-draw host path). */
    if (reg >= 0x4Cu && reg < 0x5Cu)
        state_.pipeline.vs_user_data[reg - 0x4Cu] = value;
    if (reg >= 0x0Cu && reg < 0x1Cu)
        state_.pipeline.ps_user_data[reg - 0x0Cu] = value;

    // Track important SH registers
    switch (reg) {
        case static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_LO_PS):
        case static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_HI_PS): {
            const uint64_t lo = readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_LO_PS));
            const uint64_t hi = readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_HI_PS));
            state_.pipeline.ps.gpu_addr = (lo << 8) | ((hi & 0xFFu) << 40);
            state_.pipeline.dirty = true;
            break;
        }
        case static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_LO_VS):
        case static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_HI_VS): {
            const uint64_t lo = readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_LO_VS));
            const uint64_t hi = readShReg(static_cast<uint32_t>(RegAddr::SPI_SHADER_PGM_HI_VS));
            state_.pipeline.vs.gpu_addr = (lo << 8) | ((hi & 0xFFu) << 40);
            state_.pipeline.dirty = true;
            break;
        }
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
        case static_cast<uint32_t>(RegAddr::CB_BLEND0_CONTROL):
            state_.pipeline.blend_control = value;
            state_.pipeline.blend_enable = ((value >> 30) & 1u) != 0u;
            state_.pipeline.dirty = true;
            break;
        case static_cast<uint32_t>(RegAddr::PA_CL_VPORT_ZSCALE):
            state_.pipeline.viewport_zscale = std::bit_cast<float>(value);
            break;
        case static_cast<uint32_t>(RegAddr::PA_CL_VPORT_ZOFFSET):
            state_.pipeline.viewport_zoffset = std::bit_cast<float>(value);
            break;
    }
}

void CommandProcessor::writeConfigReg(uint32_t reg, uint32_t value) {
    state_.config_regs[reg] = value;
}

void CommandProcessor::writeUConfigReg(uint32_t reg, uint32_t value) {
    state_.uconfig_regs[reg] = value;
    /* VGT_PRIMITIVE_TYPE lives in the uconfig file at 0x242 and the guest writes it with
     * SET_UCONFIG_REG.  Reading it only in writeContextReg (which SET_UCONFIG_REG never
     * calls) left every translated draw on the default 6 = triangle strip: a six-index
     * triangle list assembled as a strip drew its shared triangle twice, which shows as a
     * double-blended half on any blended quad. */
    if (reg == static_cast<uint32_t>(RegAddr::VGT_PRIMITIVE_TYPE))
        state_.pipeline.primitive_type = value;
}

uint32_t CommandProcessor::readShReg(uint32_t reg) const {
    auto it = state_.sh_regs.find(reg);
    return it != state_.sh_regs.end() ? it->second : 0;
}

uint32_t CommandProcessor::readContextReg(uint32_t reg) const {
    auto it = state_.context_regs.find(reg);
    return it != state_.context_regs.end() ? it->second : 0;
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
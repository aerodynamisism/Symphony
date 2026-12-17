/* PM4 command processor: decodes the guest's GCN command buffers and builds
 * Vulkan command buffers that do the same work.
 *
 * This is a vendored derivative of shadPS4's video core PM4 decoder.
 * Original copyright and license headers from shadPS4 are preserved in the
 * corresponding source files. */
#pragma once

#include "p2gpu.h"
#include <vulkan/vulkan.h>
#include <cstdint>
#include <vector>
#include <unordered_map>
#include <array>

namespace p2gpu {
class Renderer;

/* The guest-memory slice a sequential-index draw fetches from one V# buffer.  GCN adds
 * VGT_INDX_OFFSET (first_vertex) to every index; the port synthesizes indices 0..index_count-1
 * after slicing the stream at first_vertex, so only index_count records are copied. */
struct VertexFetchWindow {
    uint64_t byte_offset = 0;
    size_t bytes = 0;
};
bool computeSequentialVertexWindow(uint32_t first_vertex, uint32_t index_count, uint32_t stride,
                                   uint32_t records, VertexFetchWindow* out);

// PM4 packet types
enum class Pm4Type : uint32_t {
    TYPE_0 = 0,  // NOP, base address, etc.
    TYPE_1 = 1,  // Not used in GCN
    TYPE_2 = 2,  // Register writes (CONFIG, CONTEXT, SH, UCONFIG, QUEUE)
    TYPE_3 = 3,  // Draw/dispatch, indirect buffers, etc.
};

// PM4 type-3 opcodes (from GCN PM4 IT table)
enum class Pm4Opcode : uint32_t {
    NOP                    = 0x10,
    SET_BASE               = 0x11,
    CLEAR_STATE            = 0x12,
    INDEX_BUFFER_SIZE      = 0x13,
    DISPATCH_DIRECT        = 0x15,
    DISPATCH_INDIRECT      = 0x16,
    ATOMIC_GDS             = 0x1D,
    ATOMIC                 = 0x1E,
    OCCLUSION_QUERY        = 0x1F,
    SET_PREDICATION        = 0x20,
    REG_RMW                = 0x21,
    COND_EXEC              = 0x22,
    DRAW_INDIRECT          = 0x24,
    DRAW_INDEX_INDIRECT    = 0x25,
    INDEX_BASE             = 0x26,
    DRAW_INDEX_2           = 0x27,
    CONTEXT_CONTROL        = 0x28,
    INDEX_TYPE             = 0x2A,
    DRAW_INDEX_AUTO        = 0x2D,
    NUM_INSTANCES          = 0x2F,
    DRAW_INDEX_MULTI_AUTO  = 0x30,
    INDIRECT_BUFFER_CNST   = 0x33,
    DRAW_INDEX_OFFSET_2    = 0x35,
    DRAW_PREAMBLE          = 0x36,
    WRITE_DATA             = 0x37,
    WAIT_REG_MEM           = 0x3C,
    INDIRECT_BUFFER        = 0x3F,
    COPY_DATA              = 0x40,
    CP_DMA                 = 0x41,
    SURFACE_SYNC           = 0x43,
    EVENT_WRITE            = 0x46,
    EVENT_WRITE_EOP        = 0x47,
    EVENT_WRITE_EOS        = 0x48,
    RELEASE_MEM            = 0x49,
    PREAMBLE_CNTL          = 0x4A,
    DMA_DATA               = 0x50,
    ACQUIRE_MEM            = 0x58,
    LOAD_SH_REG            = 0x5F,
    SET_CONFIG_REG         = 0x68,
    SET_CONTEXT_REG        = 0x69,
    SET_SH_REG             = 0x76,
    SET_SH_REG_OFFSET      = 0x77,
    SET_QUEUE_REG          = 0x78,
    SET_UCONFIG_REG        = 0x79,
    WRITE_CONST_RAM        = 0x81,
    SET_SH_REG_INDEX       = 0x9B,
    SET_RESOURCES          = 0xA0,
};

// Register addresses (subset used by Peggle 2)
enum class RegAddr : uint32_t {
    // Context registers
    CB_COLOR0_BASE         = 0x318,
    CB_COLOR0_INFO         = 0x31C,
    CB_COLOR0_ATTRIB       = 0x31D,
    CB_COLOR0_DIM          = 0x31E,
    CB_COLOR0_CMASK        = 0x31F,
    CB_COLOR0_FMASK        = 0x320,
    CB_COLOR1_BASE         = 0x324,
    // ... more color targets

    PA_CL_VPORT_XSCALE     = 0x10F,
    PA_CL_VPORT_XOFFSET    = 0x110,
    PA_CL_VPORT_YSCALE     = 0x111,
    PA_CL_VPORT_YOFFSET    = 0x112,
    PA_CL_VPORT_ZSCALE     = 0x113,
    PA_CL_VPORT_ZOFFSET    = 0x114,

    CB_BLEND0_CONTROL      = 0x1E0,

    VGT_PRIMITIVE_TYPE     = 0x242,
    VGT_INSTANCE_STEP_RATE = 0x24A,

    // SH registers (shader user data)
    SPI_SHADER_PGM_LO_PS   = 0x008,
    SPI_SHADER_PGM_HI_PS   = 0x009,
    SPI_SHADER_PGM_LO_VS   = 0x048,
    SPI_SHADER_PGM_HI_VS   = 0x049,
    SPI_SHADER_USER_DATA_PS_0 = 0x00C,
    SPI_SHADER_USER_DATA_VS_0 = 0x04C,
    /* Guest descriptor windows, measured in the guest's own SET_SH_REG stream
     * (docs/GRAPHICS.md, "The composition draw's user data, T# and sample"):
     *   SH 0x10..0x13  pixel-stage T# (image resource descriptor, 4 dwords written)
     *   SH 0x54..0x57  vertex-stage V# (buffer resource descriptor, 4 dwords) */
    SH_PS_TEX_RESOURCE   = 0x010,
    SH_VS_VERTEX_BUFFER  = 0x054,
};

// PM4 packet header
struct Pm4Header {
    uint32_t type : 2;      // bits 0-1
    uint32_t opcode : 8;    // bits 2-9 (for type 3)
    uint32_t count : 14;    // bits 10-23 (payload dwords - 1 for type 3)
    uint32_t reserved : 8;  // bits 24-31
};

// Decoded PM4 packet
struct Pm4Packet {
    Pm4Type type;
    Pm4Opcode opcode;
    uint32_t count;          // Number of payload dwords
    uint32_t header_dword;   // Raw header dword
    const uint32_t* payload; // Pointer to payload in the command buffer
    uint32_t offset;         // Offset in command buffer (dwords)
};

/* Walks a DCB/CCB word stream.  It is separate from CommandProcessor so the
 * framing can be tested on captured guest bytes without a Vulkan device, and
 * so one set of rules decides where every packet starts and ends. */
class Pm4Walker {
public:
    Pm4Walker(const uint32_t* dwords, size_t count);
    /* Fills out with the next accepted packet.  Returns false at the end. */
    bool next(Pm4Packet& out);
    uint64_t skipped() const { return skipped_; }
    static bool isKnownOpcode(uint32_t opcode);

private:
    const uint32_t* dwords_;
    size_t count_;
    size_t at_ = 0;
    uint64_t skipped_ = 0;
};

// Shader stage
enum class ShaderStage {
    VS = 0,
    PS = 1,
    CS = 2,
    ES = 3,
    GS = 4,
    HS = 5,
    LS = 6,
};

// Bound shader program
struct BoundShader {
    uint64_t gpu_addr;       // GPU address of the shader binary
    uint32_t code_size;      // Size of the shader code in bytes
    ShaderStage stage;       // Shader stage
    // Decoded shader info (filled after translation)
    uint32_t num_sgprs = 0;
    uint32_t num_vgprs = 0;
    uint32_t scratch_size = 0;
    bool has_image_sample = false;
};

// Resource descriptor (buffer/image/sampler)
struct ResourceDescriptor {
    enum class Type { Buffer, Image, Sampler } type;
    uint64_t base_address;   // GPU address (for buffer/image)
    uint32_t num_records;    // Number of records (for buffer)
    uint32_t format;         // Data format (for buffer/image)
    uint32_t stride;         // Stride in bytes (for buffer)
    // For image:
    uint32_t width, height, depth;
    uint32_t array_size;
    uint32_t mip_levels;
    uint32_t tiling_index;
    // For sampler:
    uint32_t clamp_mode;
    uint32_t filter_mode;
    uint32_t mip_filter;
    uint32_t max_aniso;
    uint32_t min_lod, max_lod;
    uint32_t border_color;
};

// Pipeline state object (simplified for 2D)
struct PipelineState {
    // Shader programs
    BoundShader vs;
    BoundShader ps;

    // Render target state
    struct RenderTarget {
        uint64_t base_address;
        uint32_t info;
        uint32_t attrib;
        uint32_t pitch;
        uint32_t width, height;
    } rt;

    // Viewport
    float viewport_xscale = 1.0f, viewport_xoffset = 0.0f;
    float viewport_yscale = 1.0f, viewport_yoffset = 0.0f;
    float viewport_zscale = 1.0f, viewport_zoffset = 0.0f;

    // Primitive type
    uint32_t primitive_type = 6; // Triangle strip

    // Blend control (CB_BLEND0_CONTROL 0x1E0): GCN layout; bit 30 enables blend.
    uint32_t blend_control = 0;
    bool blend_enable = false;

    // Vertex buffer binding
    struct VertexBuffer {
        uint64_t base_address;
        uint32_t stride;
        uint32_t format;
    } vertex_buffer;

    // Constant buffer (vertex shader)
    struct ConstantBuffer {
        uint64_t base_address;
        uint32_t num_records; // 16 dwords = 64 bytes
    } vs_constants;

    // Pixel shader resource/sampler bindings
    ResourceDescriptor ps_resource;
    ResourceDescriptor ps_sampler;

    // User SGPRs (shader constants)
    uint32_t vs_user_data[16] = {};
    uint32_t ps_user_data[16] = {};

    bool dirty = true;
};

// Command processor state
struct CommandProcessorState {
    // Current pipeline state
    PipelineState pipeline;

    // Register state (shadow of what the GPU sees)
    std::unordered_map<uint32_t, uint32_t> config_regs;
    std::unordered_map<uint32_t, uint32_t> context_regs;
    std::unordered_map<uint32_t, uint32_t> sh_regs;
    std::unordered_map<uint32_t, uint32_t> uconfig_regs;
    std::unordered_map<uint32_t, uint32_t> queue_regs;

    // Shader programs bound
    BoundShader bound_vs;
    BoundShader bound_ps;

    // Event/writeback tracking
    std::vector<std::pair<uint64_t, uint64_t>> pending_events; // (addr, value)

    /* Actual colour-target extents the guest states in the NOP hint that follows a
     * CB_COLOR0_BASE write (shadPS4 video_core/amdgpu/liverpool.cpp:375-395,
     * cb_db_extent.h: width in the low 16 bits, height in the high 16 bits).  The
     * CB pitch/slice registers are tile-padded (1280x1088 for a 1215x1080 target),
     * so this is the only place the logical render-target size is named. */
    struct CbExtent {
        uint32_t width = 0;
        uint32_t height = 0;
    };
    std::unordered_map<uint32_t, CbExtent> cb_extents;

    // Statistics
    uint64_t packets_decoded = 0;
    uint64_t draws_decoded = 0;
    uint64_t packets_skipped = 0;
};

struct CbExtentHint {
    uint32_t base = 0;
    uint32_t width = 0;
    uint32_t height = 0;
};

/* Decodes the shadPS4-style logical colour-target extent hint that follows a CB_COLOR0_BASE or
 * CB_COLOR0_CMASK SET_CONTEXT_REG packet: a zero-payload 0xC0001000 NOP followed by a dword
 * holding width in the low 16 bits and height in the high 16 bits. `regs` points at the packet's
 * first value (the register number is `first`). */
bool parseCbExtentHint(uint32_t first, uint32_t values, const uint32_t* regs,
                       const uint32_t* words, size_t word_count, size_t next,
                       uint32_t current_base, CbExtentHint* out);

class CommandProcessor {
public:
    CommandProcessor();
    ~CommandProcessor();

    /* Resolves a stream GPU address to host bytes (the guest's memory layer). */
    typedef const uint8_t* (*ResolveFn)(void* ctx, uint64_t gpu_addr, size_t len);

    // Decode a command buffer and build Vulkan commands. Addresses inside the stream go
    // through `resolve`; returns true if the buffer contained draws.
    bool decodeAndExecute(const uint8_t* cmd_buffer, size_t cmd_bytes,
                          uint64_t cmd_gpu_addr, ResolveFn resolve, void* resolve_ctx,
                          VkCommandBuffer vk_cmd_buffer);
    /* Marks the boundary of one guest GPU submission. A submission's command buffers share one
     * texture-validation epoch, so a texture sampled by several buffers is hashed once per
     * submission instead of once per buffer. */
    void beginSubmission();
    void endSubmission();

    // Get current pipeline state
    const PipelineState& getPipelineState() const { return state_.pipeline; }

    // Reset for new frame
    void resetFrame();

    /* The renderer decoded draws and resource bindings are recorded through (null = decode only). */
    void setRenderer(Renderer* renderer) { renderer_ = renderer; }

    /* Called after a translated draw that sampled a guest T#/S#.  The GPU context
     * uses it to capture the headless target once the draw has completed. */
    typedef void (*GuestTextureDrawObserver)(void* ctx);
    void setGuestTextureDrawObserver(GuestTextureDrawObserver fn, void* ctx) {
        guest_observer_ = fn;
        guest_observer_ctx_ = ctx;
    }
    uint64_t texturedGuestDrawCount() const { return textured_guest_draws_; }
    /* True when the most recent RGBA8 guest source had at least one non-zero byte.  The
     * headless readback waits for this so it compares real content, not an all-black
     * composition surface that the guest has not filled yet. */
    bool guestTextureSourceNonBlack() const { return guest_texture_source_nonblack_; }

    // Statistics
    uint64_t getDrawsDecoded() const { return state_.draws_decoded; }
    uint64_t getPacketsDecoded() const { return state_.packets_decoded; }
    uint64_t getPacketsSkipped() const { return state_.packets_skipped; }

private:
    CommandProcessorState state_;
    Renderer* renderer_ = nullptr;
    ResolveFn resolve_ = nullptr;
    void* resolve_ctx_ = nullptr;

    // Packet decoding
    bool decodePacket(const uint32_t*& ptr, const uint32_t* end, Pm4Packet& packet);
    void executePacket(const Pm4Packet& packet, VkCommandBuffer vk_cmd_buffer);

    // Type-3 packet handlers
    void handleDrawIndexAuto(const Pm4Packet& packet, VkCommandBuffer vk_cmd_buffer);
    /* Guest-program draw: loads the VS/PS bytes the SH program registers name, translates
     * them, decodes the V# fetch descriptors into a Vulkan vertex layout and draws. Refuses
     * the draw (no pixels) when a shader opcode or descriptor field is not supported. */
    bool tryTranslatedDraw(uint32_t index_count);
    void handleSetShReg(const Pm4Packet& packet);
    void handleSetContextReg(const Pm4Packet& packet);
    void handleSetConfigReg(const Pm4Packet& packet);
    void handleSetUConfigReg(const Pm4Packet& packet);
    void handleEventWriteEop(const Pm4Packet& packet, const uint8_t* guest_memory);
    void handleWriteData(const Pm4Packet& packet, const uint8_t* guest_memory);
    void handleWaitRegMem(const Pm4Packet& packet);
    void handleCopyData(const Pm4Packet& packet, const uint8_t* guest_memory);
    void handleCpDma(const Pm4Packet& packet, const uint8_t* guest_memory);
    void handleAcquireMem(const Pm4Packet& packet);
    void handleReleaseMem(const Pm4Packet& packet);
    void handleLoadShReg(const Pm4Packet& packet);
    void handleSetShRegOffset(const Pm4Packet& packet);
    void handleWriteConstRam(const Pm4Packet& packet);
    void handleSetResources(const Pm4Packet& packet);
    /* Decodes one 4-dword GCN image resource descriptor (T#) and binds its texels to the
     * fragment sampler; used by SET_RESOURCES and by the PS user-data window SH 0x10. */
    bool bindImageDescriptor(const uint32_t d[4], const char* what);
    /* Binds one decoded T#/S# descriptor pair (8 + 4 dwords, resolved from pixel user data
     * or a scalar load) to the translated fragment sampler slot `slot`.  The descriptor
     * window fields srsrc/ssamp name the source for diagnostics.  When the T# names a
     * rendered target, *sampled_target receives its GPU address. */
    bool bindGuestTextureForDraw(const uint32_t td[8], const uint32_t sd[4], uint32_t slot,
                                 uint32_t srsrc, uint32_t ssamp, uint64_t* sampled_target);
    GuestTextureDrawObserver guest_observer_ = nullptr;
    void* guest_observer_ctx_ = nullptr;
    uint64_t textured_guest_draws_ = 0;
    /* Decoded BC3 guest textures, keyed by the T#/S# descriptors and the source content hash.
     * A descriptor's texels can be rewritten between submissions, so the content is re-hashed
     * once per decode epoch (one submitted command buffer) and the blocks are detiled again
     * only when the hash changes. The renderer keeps the matching Vulkan images in its own
     * bounded cache, so switching back to a previously bound atlas is a descriptor latch, not
     * a detile and upload (measured (oy): alternating target and atlas draws re-uploaded the
     * 2048x2048 BC3 atlas 923 times in 45 s, 6.4 s of backend time). The tutorial's working set
     * exceeds the old 8-entry FIFO bound (measured (pl): 2,568 evictions in 125 s), so the cache
     * is now a 64-entry LRU. */
    struct Bc3TextureEntry {
        uint32_t t[8] = {};
        uint32_t s[4] = {};
        uint64_t source_base = 0;
        size_t source_span = 0;
        uint64_t source_hash = 0;
        uint64_t key = 0;
        uint64_t validated_epoch = 0;
        uint64_t last_use = 0;
        std::vector<uint8_t> blocks;
    };
    std::vector<Bc3TextureEntry> bc3_cache_;
    size_t bc3_cache_bytes_ = 0;
    uint64_t bc3_use_clock_ = 0;
    uint64_t decode_epoch_ = 0;
    bool submission_epoch_held_ = false;
    void invalidateTextureCache();
    bool guest_texture_source_nonblack_ = false;

    // Register access
    void writeShReg(uint32_t reg, uint32_t value);
    void writeContextReg(uint32_t reg, uint32_t value);
    void writeConfigReg(uint32_t reg, uint32_t value);
    void writeUConfigReg(uint32_t reg, uint32_t value);
    uint32_t readShReg(uint32_t reg) const;
    uint32_t readContextReg(uint32_t reg) const;

    // Pipeline management
    bool isPipelineDirty() const;
    void applyPipeline(VkCommandBuffer vk_cmd_buffer);

    // Resource resolution
    const uint8_t* resolveGpuAddress(uint64_t gpu_addr, size_t size) const;

    // Shader binding
    void bindShader(ShaderStage stage, uint64_t gpu_addr);
    void loadShaderBinary(BoundShader& shader, const uint8_t* guest_memory);
};

} // namespace p2gpu

/* Guest image (T#) and sampler (S#) descriptors, and the detile walk the fragment
 * sampler needs.
 *
 * The field layouts are ported from shadPS4's video core:
 *   third_party/refs/shadPS4/src/video_core/amdgpu/resource.h:154-208 (Image),
 *   resource.h:376-520 (Sampler), tiling.h:81-110 (TileMode), tiling.cpp:349-390
 *   (CalculateMacrotileMode) and host_shaders/tiling.comp:66-416 (the display
 *   micro-tile order and the macro-tile address).  See gpu/VENDOR.txt.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace p2gpu {

struct GuestImageDescriptor {
    uint32_t raw[8] = {};
    uint64_t base = 0;
    uint32_t dfmt = 0;
    uint32_t nfmt = 0;
    uint32_t mtype = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depth = 0;
    uint32_t pitch = 0;
    uint32_t tile = 0;
    uint32_t type = 0;
    uint32_t dst_sel = 0;
};

struct GuestSamplerDescriptor {
    uint32_t raw[4] = {};
    uint64_t raw0 = 0;
    uint64_t raw1 = 0;
    uint32_t clamp_x = 0;
    uint32_t clamp_y = 0;
    uint32_t clamp_z = 0;
    uint32_t max_aniso = 0;
    uint32_t filter_mode = 0;
    uint32_t min_lod = 0;
    uint32_t max_lod = 0;
    uint32_t mag_filter = 0;
    uint32_t min_filter = 0;
    uint32_t mip_filter = 0;
    uint32_t border_color = 0;
};

/* Decodes the eight dwords the guest programs at the T# window its IMAGE_SAMPLE
 * srsrc names.  `why` gets a specific reason when a field is outside the layouts
 * this port establishes. */
bool decodeGuestImage(const uint32_t d[8], GuestImageDescriptor& out, std::string& why);

/* Decodes the four dwords the guest programs at the S# window its IMAGE_SAMPLE
 * ssamp names (sampler resource definition, shadPS4 resource.h:437-520). */
bool decodeGuestSampler(const uint32_t d[4], GuestSamplerDescriptor& out, std::string& why);

/* Number of guest bytes a tiled image address can reach.  For tile mode 10 this
 * is the macro-tile footprint, including the padding rows the guest allocates to
 * a whole 64-row macro tile. */
size_t guestImageSpan(const GuestImageDescriptor& image);

/* 64-bit content hash of a guest texture surface, used to validate cached decodes.
 * Four independent FNV-style lanes remove the serial multiply dependency of a single
 * chain, so the 4096x4096 BC3 atlas is checked at memory speed. */
uint64_t guestTextureHash(const uint8_t* p, size_t n);

/* True for the one tiled colour layout this pass establishes: tiling_index 10
 * (Display2DThin), eight eight-bit components, UNORM. */
bool guestImageIsDisplay2DThinRGBA8(const GuestImageDescriptor& image);

/* True for the guest's 4096x4096 BC3 UI atlas: tiling_index 13 (Thin1DThin,
 * micro-tiled only), data_format 37 (BC3), UNORM. */
bool guestImageIsThin1DBC3(const GuestImageDescriptor& image);

/* True for a row-major R8 UNORM surface: tiling_index 8/31 (DisplayLinearAligned,
 * DisplayLinearGeneral), data_format 1 (8-bit single channel), UNORM. */
bool guestImageIsLinearR8(const GuestImageDescriptor& image);

/* Converts a linear R8 surface to tightly packed one-byte rows, applying the
 * dst_sel of the red component (the other components are zero/one). */
bool detileGuestImageR8(const GuestImageDescriptor& image, const uint8_t* source,
                        size_t source_bytes, std::vector<uint8_t>& r8, std::string& why);

/* Gathers the BC3 blocks of a Thin1DThin surface into linear block order.  The
 * 8x8-block micro tile is Morton-ordered inside, micro tiles are row-major: the
 * same walk Ryty/peggle2-nx use for this atlas (kLog2BlockThin4KB). */
bool detileGuestImageBC3(const GuestImageDescriptor& image, const uint8_t* source,
                         size_t source_bytes, std::vector<uint8_t>& blocks, std::string& why);

/* Converts the guest's surface bytes to tightly packed RGBA8 rows, in the
 * component order the T# dst_sel names.  For linear tiles 8/31 the source rows
 * use the descriptor pitch.  Fails with a named reason rather than reading a
 * layout this port cannot establish. */
bool detileGuestImage(const GuestImageDescriptor& image, const uint8_t* source,
                      size_t source_bytes, std::vector<uint8_t>& rgba, std::string& why);

} // namespace p2gpu

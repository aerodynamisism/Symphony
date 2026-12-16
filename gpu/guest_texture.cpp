#include "guest_texture.hpp"

#include <cstring>

#include <algorithm>
#include <cstdio>

namespace p2gpu {
namespace {

constexpr uint32_t kCompZero = 0;
constexpr uint32_t kCompOne = 1;
constexpr uint32_t kCompRawOne = 2;
constexpr uint32_t kCompRed = 4;
constexpr uint32_t kCompGreen = 5;
constexpr uint32_t kCompBlue = 6;
constexpr uint32_t kCompAlpha = 7;

/* Display2DThin's fixed parameters at 32 bits per pixel, one sample, from
 * shadPS4 amdgpu/tiling.h:35-50 and amdgpu/tiling.cpp:374-390 (Display micro
 * tile mode, Array2DTiledThin1, 32bpp -> MacroTileMode::Mode_1x1_16) and
 * host_shaders/tiling.comp:340-416 (P8_32x32_16x16, 8 pipes, 1 bank wide and
 * high, 16 banks, aspect 2, 256-byte micro tiles). */
constexpr uint32_t kMicroTileWidth = 8;
constexpr uint32_t kMicroTileHeight = 8;
constexpr uint32_t kMicroTileBytes = 256;
constexpr uint32_t kMacroTileWidth = 128;
constexpr uint32_t kMacroTileHeight = 64;
constexpr uint32_t kMacroTileBytes = 32768;
/* tiling.comp:370-371: the macro-tile contribution to the *unswizzled* offset is
 * micro_tile_bytes * (macro_pitch/micro_width) * (macro_height/micro_height) /
 * (pipes*banks) = 256 for this mode; the pipe/bank bits carry the rest of the
 * 32 KiB physical tile. */
constexpr uint32_t kMacroTileOffsetStep = 256;
constexpr uint32_t kBytesPerPixel = 4;

uint32_t bit(uint32_t v, uint32_t n) { return (v >> n) & 1u; }

/* tiling.comp:66-119, MICRO_TILE_MODE == ADDR_SURF_DISPLAY_MICRO_TILING and
 * BITS_PER_PIXEL == 32: p0=x0, p1=x1, p2=y0, p3=x2, p4=y1, p5=y2. */
uint32_t displayPixelIndex(uint32_t x, uint32_t y) {
    const uint32_t x0 = bit(x, 0);
    const uint32_t x1 = bit(x, 1);
    const uint32_t x2 = bit(x, 2);
    const uint32_t y0 = bit(y, 0);
    const uint32_t y1 = bit(y, 1);
    const uint32_t y2 = bit(y, 2);
    return x0 | (x1 << 1) | (y0 << 2) | (x2 << 3) | (y1 << 4) | (y2 << 5);
}

/* tiling.comp:340-416: ComputeSurfaceAddrFromCoordMacroTiled with the constants
 * above.  TILE_SPLIT_BYTES is 512 for this mode, larger than a 256-byte micro
 * tile, so the tile-split path is never taken (one slice, no split rotation). */
uint32_t displayMacroOffset(uint32_t x, uint32_t y, uint32_t macro_tiles_per_row) {
    const uint32_t element = displayPixelIndex(x, y) * kBytesPerPixel;
    const uint32_t macro_x = x / kMacroTileWidth;
    const uint32_t macro_y = y / kMacroTileHeight;
    const uint32_t macro_offset =
        (macro_y * macro_tiles_per_row + macro_x) * kMacroTileOffsetStep;

    const uint32_t pipe_x = x / kMicroTileWidth;
    const uint32_t pipe_y = y / kMicroTileHeight;
    const uint32_t pipe =
        (bit(pipe_x, 0) ^ bit(pipe_y, 0) ^ bit(pipe_x, 1)) |
        ((bit(pipe_x, 1) ^ bit(pipe_y, 1)) << 1) |
        ((bit(pipe_x, 2) ^ bit(pipe_y, 2)) << 2);

    const uint32_t bank_x = x / 64u;
    const uint32_t bank_y = y / kMicroTileHeight;
    const uint32_t bank =
        (bit(bank_x, 0) ^ bit(bank_y, 3)) |
        ((bit(bank_x, 1) ^ bit(bank_y, 2) ^ bit(bank_y, 3)) << 1) |
        ((bit(bank_x, 2) ^ bit(bank_y, 1)) << 2) |
        ((bit(bank_x, 3) ^ bit(bank_y, 0)) << 3);

    const uint32_t total = macro_offset + element;
    return (total & 0xffu) | (pipe << 8) | (bank << 11) |
           ((total >> 8) << 15);
}

uint8_t swizzledComponent(uint32_t select, const uint8_t raw[4]) {
    switch (select) {
        case kCompRed: return raw[0];
        case kCompGreen: return raw[1];
        case kCompBlue: return raw[2];
        case kCompAlpha: return raw[3];
        case kCompOne: return 255;
        case kCompZero:
        case kCompRawOne: /* ImageViewMapping maps RawOne to zero for UNORM. */
        default: return 0;
    }
}

} // namespace

bool decodeGuestImage(const uint32_t d[8], GuestImageDescriptor& out, std::string& why) {
    for (unsigned i = 0; i < 8u; i++) out.raw[i] = d[i];
    const uint64_t lo = static_cast<uint64_t>(d[0]) | (static_cast<uint64_t>(d[1]) << 32);
    const uint64_t base_field = lo & 0x3FFFFFFFFFull;
    out.base = base_field << 8;
    out.dfmt = static_cast<uint32_t>((lo >> 52) & 0x3Fu);
    out.nfmt = static_cast<uint32_t>((lo >> 58) & 0x0Fu);
    out.mtype = static_cast<uint32_t>((lo >> 62) & 0x3u);
    out.width = (d[2] & 0x3FFFu) + 1u;
    out.height = ((d[2] >> 14) & 0x3FFFu) + 1u;
    out.dst_sel = d[3] & 0xFFFu;
    out.tile = (d[3] >> 20) & 0x1Fu;
    out.type = (d[3] >> 28) & 0xFu;
    out.depth = (d[4] & 0x1FFFu) + 1u;
    out.pitch = ((d[4] >> 13) & 0x3FFFu) + 1u;

    if (!base_field) {
        why = "T# base field is zero";
        return false;
    }
    if (!out.width || !out.height) {
        why = "T# width or height is zero";
        return false;
    }
    if (!(out.type & 0x8u)) {
        why = "T# type " + std::to_string(out.type) + " is not a colour image";
        return false;
    }
    return true;
}

bool decodeGuestSampler(const uint32_t d[4], GuestSamplerDescriptor& out, std::string& why) {
    for (unsigned i = 0; i < 4u; i++) out.raw[i] = d[i];
    out.raw0 = static_cast<uint64_t>(d[0]) | (static_cast<uint64_t>(d[1]) << 32);
    out.raw1 = static_cast<uint64_t>(d[2]) | (static_cast<uint64_t>(d[3]) << 32);
    out.clamp_x = static_cast<uint32_t>(out.raw0 & 0x7u);
    out.clamp_y = static_cast<uint32_t>((out.raw0 >> 3) & 0x7u);
    out.clamp_z = static_cast<uint32_t>((out.raw0 >> 6) & 0x7u);
    out.max_aniso = static_cast<uint32_t>((out.raw0 >> 9) & 0x7u);
    out.filter_mode = static_cast<uint32_t>((out.raw0 >> 29) & 0x3u);
    out.min_lod = static_cast<uint32_t>((out.raw0 >> 32) & 0xFFFu);
    out.max_lod = static_cast<uint32_t>((out.raw0 >> 44) & 0xFFFu);
    out.mag_filter = static_cast<uint32_t>((out.raw1 >> 20) & 0x3u);
    out.min_filter = static_cast<uint32_t>((out.raw1 >> 22) & 0x3u);
    out.mip_filter = static_cast<uint32_t>((out.raw1 >> 26) & 0x3u);
    out.border_color = static_cast<uint32_t>((out.raw1 >> 62) & 0x3u);

    if (out.filter_mode != 0u) {
        why = "S# filter_mode " + std::to_string(out.filter_mode) +
              " is a min/max filter, not the sampled colour path";
        return false;
    }
    if (out.max_aniso > 4u) {
        why = "S# max_aniso " + std::to_string(out.max_aniso) + " is outside 0..4";
        return false;
    }
    if (out.mag_filter > 3u || out.min_filter > 3u || out.mip_filter > 2u) {
        why = "S# filter encoding is outside the reference's Filter/MipFilter enums";
        return false;
    }
    return true;
}

bool guestImageIsDisplay2DThinRGBA8(const GuestImageDescriptor& image) {
    return image.tile == 10u && image.dfmt == 10u && image.nfmt == 0u &&
           image.depth == 1u && image.type == 9u;
}

/* tiling_index 13 = Thin1DThin -> Array1DTiledThin1 (shadPS4 tiling.h:94, 116),
 * which is micro-tiled only.  data_format 37 is BC3, four 4x4 texel blocks per
 * 128-bit element (amdgpu/resource.h:154, struct Image). */
bool guestImageIsThin1DBC3(const GuestImageDescriptor& image) {
    return image.tile == 13u && image.dfmt == 37u && image.nfmt == 0u &&
           image.depth == 1u && image.type == 9u;
}

bool guestImageIsLinearR8(const GuestImageDescriptor& image) {
    return (image.tile == 8u || image.tile == 31u) && image.dfmt == 1u &&
           image.nfmt == 0u && image.depth == 1u && image.type == 9u;
}

bool detileGuestImageR8(const GuestImageDescriptor& image, const uint8_t* source,
                        size_t source_bytes, std::vector<uint8_t>& r8, std::string& why) {
    if (!source) {
        why = "T# source pointer is null";
        return false;
    }
    if (!guestImageIsLinearR8(image)) {
        why = "T# tiling_index " + std::to_string(image.tile) + " / data_format " +
              std::to_string(image.dfmt) + " / num_format " + std::to_string(image.nfmt) +
              " is not linear R8 UNORM";
        return false;
    }
    if (image.pitch < image.width) {
        why = "T# pitch " + std::to_string(image.pitch) + " is smaller than width " +
              std::to_string(image.width);
        return false;
    }
    const size_t need = guestImageSpan(image);
    if (!need) {
        why = "T# pitch " + std::to_string(image.pitch) + " is not a whole R8 row";
        return false;
    }
    if (source_bytes < need) {
        why = "T# source window is " + std::to_string(source_bytes) + " bytes, the layout needs " +
              std::to_string(need);
        return false;
    }
    r8.assign(static_cast<size_t>(image.width) * image.height, 0u);
    const uint32_t select = image.dst_sel & 0x7u;
    for (uint32_t y = 0; y < image.height; y++) {
        const uint8_t* row = source + static_cast<size_t>(y) * image.pitch;
        uint8_t* dst = r8.data() + static_cast<size_t>(y) * image.width;
        for (uint32_t x = 0; x < image.width; x++) {
            const uint8_t raw[4] = {row[x], 0u, 0u, 0u};
            dst[x] = swizzledComponent(select, raw);
        }
    }
    return true;
}

size_t guestImageSpan(const GuestImageDescriptor& image) {
    if (image.tile == 10u) {
        if (!image.pitch || image.pitch % kMacroTileWidth != 0u)
            return 0;
        const size_t macro_tiles_per_row = image.pitch / kMacroTileWidth;
        const size_t macro_rows =
            (static_cast<size_t>(image.height) + kMacroTileHeight - 1u) / kMacroTileHeight;
        return macro_tiles_per_row * macro_rows * kMacroTileBytes;
    }
    if (image.tile == 8u || image.tile == 31u) {
        if (image.pitch < image.width)
            return 0;
        const size_t bpp = image.dfmt == 1u ? 1u : image.dfmt == 10u ? kBytesPerPixel : 0u;
        if (!bpp)
            return 0;
        return static_cast<size_t>(image.pitch) * image.height * bpp;
    }
    if (image.tile == 13u) {
        if (image.pitch < image.width || image.pitch % 4u != 0u)
            return 0;
        const size_t blocks_per_row = image.pitch / 4u;
        if (blocks_per_row % 8u != 0u)
            return 0;
        const size_t block_height = (static_cast<size_t>(image.height) + 3u) / 4u;
        return (blocks_per_row / 8u) * ((block_height + 7u) / 8u) * 1024u;
    }
    return 0;
}

bool detileGuestImageBC3(const GuestImageDescriptor& image, const uint8_t* source,
                        size_t source_bytes, std::vector<uint8_t>& blocks, std::string& why) {
    if (!source) {
        why = "BC3 source pointer is null";
        return false;
    }
    if (!guestImageIsThin1DBC3(image)) {
        why = "T# tiling_index " + std::to_string(image.tile) + " / data_format " +
              std::to_string(image.dfmt) + " is not Thin1DThin BC3 UNORM";
        return false;
    }
    if (image.pitch % 4u != 0u || (image.pitch / 4u) % 8u != 0u) {
        why = "BC3 pitch " + std::to_string(image.pitch) + " is not a whole 32-texel micro tile";
        return false;
    }
    const size_t blocks_per_row = image.pitch / 4u;
    const size_t block_width = (static_cast<size_t>(image.width) + 3u) / 4u;
    const size_t block_height = (static_cast<size_t>(image.height) + 3u) / 4u;
    const size_t micro_tiles_per_row = blocks_per_row / 8u;
    const size_t need = guestImageSpan(image);
    if (source_bytes < need) {
        why = "BC3 source window is " + std::to_string(source_bytes) + " bytes, the layout needs " +
              std::to_string(need);
        return false;
    }

    blocks.assign(block_width * block_height * 16u, 0u);
    for (size_t by = 0; by < block_height; by++) {
        for (size_t bx = 0; bx < block_width; bx++) {
            const uint32_t inside = static_cast<uint32_t>(
                (bx & 1u) | ((by & 1u) << 1) | (((bx >> 1) & 1u) << 2) |
                (((by >> 1) & 1u) << 3) | (((bx >> 2) & 1u) << 4) |
                (((by >> 2) & 1u) << 5));
            const size_t micro = (by / 8u) * micro_tiles_per_row + bx / 8u;
            const size_t offset = (micro * 64u + inside) * 16u;
            if (offset + 16u > source_bytes) {
                why = "BC3 micro-tile address " + std::to_string(offset) +
                      " runs past the source window";
                return false;
            }
            memcpy(blocks.data() + (by * block_width + bx) * 16u, source + offset, 16u);
        }
    }
    return true;
}

bool detileGuestImage(const GuestImageDescriptor& image, const uint8_t* source,
                      size_t source_bytes, std::vector<uint8_t>& rgba, std::string& why) {
    if (!source) {
        why = "T# source pointer is null";
        return false;
    }
    if (image.dfmt != 10u || image.nfmt != 0u || image.depth != 1u) {
        why = "T# data_format " + std::to_string(image.dfmt) + " / num_format " +
              std::to_string(image.nfmt) + " / depth " + std::to_string(image.depth) +
              " is not the 8_8_8_8 UNORM colour layout";
        return false;
    }
    if (image.tile != 8u && image.tile != 31u && image.tile != 10u) {
        why = "T# tiling_index " + std::to_string(image.tile) +
              " is neither linear (8/31) nor Display2DThin (10)";
        return false;
    }
    if (image.pitch < image.width) {
        why = "T# pitch " + std::to_string(image.pitch) + " is smaller than width " +
              std::to_string(image.width);
        return false;
    }

    const size_t need = guestImageSpan(image);
    if (!need) {
        why = "T# pitch " + std::to_string(image.pitch) + " is not a whole " +
              std::to_string(kMacroTileWidth) + "-pixel Display2DThin macro tile";
        return false;
    }
    if (source_bytes < need) {
        why = "T# source window is " + std::to_string(source_bytes) + " bytes, the layout needs " +
              std::to_string(need);
        return false;
    }

    rgba.assign(static_cast<size_t>(image.width) * image.height * 4u, 0u);
    const size_t macro_tiles_per_row =
        image.tile == 10u ? image.pitch / kMacroTileWidth : 0u;

    for (uint32_t y = 0; y < image.height; y++) {
        for (uint32_t x = 0; x < image.width; x++) {
            size_t offset;
            if (image.tile == 10u)
                offset = displayMacroOffset(x, y, static_cast<uint32_t>(macro_tiles_per_row));
            else
                offset = (static_cast<size_t>(y) * image.pitch + x) * kBytesPerPixel;

            const uint8_t* raw = source + offset;
            uint8_t* dst = rgba.data() +
                           (static_cast<size_t>(y) * image.width + x) * 4u;
            for (uint32_t c = 0; c < 4u; c++) {
                const uint32_t select = (image.dst_sel >> (c * 3u)) & 0x7u;
                dst[c] = swizzledComponent(select, raw);
            }
        }
    }
    return true;
}

uint64_t guestTextureHash(const uint8_t* p, size_t n) {
    uint64_t a = 1469598103934665603ull;
    uint64_t b = 1099511628211ull;
    uint64_t c = 0x9e3779b97f4a7c15ull;
    uint64_t d = 0xc2b2ae3d27d4eb4full;
    size_t i = 0;
    if (p) {
        for (; i + 32u <= n; i += 32u) {
            uint64_t v0, v1, v2, v3;
            memcpy(&v0, p + i + 0u, 8u);
            memcpy(&v1, p + i + 8u, 8u);
            memcpy(&v2, p + i + 16u, 8u);
            memcpy(&v3, p + i + 24u, 8u);
            a = (a ^ v0) * 1099511628211ull;
            b = (b ^ v1) * 1099511628211ull;
            c = (c ^ v2) * 1099511628211ull;
            d = (d ^ v3) * 1099511628211ull;
        }
        for (; i + 8u <= n; i += 8u) {
            uint64_t v;
            memcpy(&v, p + i, 8u);
            a = (a ^ v) * 1099511628211ull;
        }
        for (; i < n; i++)
            a = (a ^ p[i]) * 1099511628211ull;
    }
    a ^= b; a *= 0x9e3779b97f4a7c15ull;
    a ^= (c << 29) | (c >> 35); a *= 0xc2b2ae3d27d4eb4full;
    a ^= (d << 43) | (d >> 21); a *= 0x165667b19e3779f9ull;
    a ^= a >> 29;
    return a | 1ull;
}

} // namespace p2gpu

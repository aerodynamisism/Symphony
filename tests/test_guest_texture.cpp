/* The guest T#/S# decode and Display2DThin detile the pixel sampler uses.
 *
 * The T# words and S# words below are the real values a Peggle 2 run programmed
 * at SH 0x10 and SH 0x18 (measured 2026-12-14, pass (oq)).  The surface bytes
 * are synthetic so each expected offset is an explicit, checkable value.
 */
#include "guest_texture.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

using namespace p2gpu;

static int failures;

static void expect_u32(const char* what, uint32_t got, uint32_t want) {
    if (got != want) {
        printf("FAIL: %s = %u (0x%x), want %u (0x%x)\n", what, got, got, want, want);
        failures++;
    }
}

static void expect_u64(const char* what, uint64_t got, uint64_t want) {
    if (got != want) {
        printf("FAIL: %s = 0x%llx, want 0x%llx\n", what,
               (unsigned long long)got, (unsigned long long)want);
        failures++;
    }
}

static void put_pixel(std::vector<uint8_t>& source, size_t offset, uint8_t r, uint8_t g,
                      uint8_t b, uint8_t a) {
    source[offset + 0] = r;
    source[offset + 1] = g;
    source[offset + 2] = b;
    source[offset + 3] = a;
}

static void expect_rgba(const std::vector<uint8_t>& rgba, uint32_t width, uint32_t x, uint32_t y,
                        uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    const size_t at = (static_cast<size_t>(y) * width + x) * 4u;
    if (rgba[at + 0] != r || rgba[at + 1] != g || rgba[at + 2] != b || rgba[at + 3] != a) {
        printf("FAIL: pixel (%u,%u) = %u %u %u %u, want %u %u %u %u\n", x, y, rgba[at + 0],
               rgba[at + 1], rgba[at + 2], rgba[at + 3], r, g, b, a);
        failures++;
    }
}

int main() {
    /* Real guest T# at SH 0x10: base 0x1f9bf8000, 8_8_8_8 UNORM, 1920x1080,
     * tiling_index 10 (Display2DThin), type 9 (Color2D), pitch 1920. */
    const uint32_t tsharp[8] = {0x01f9bf80u, 0x00a00000u, 0x010dc77fu, 0x94a00f2eu,
                                0x00efe000u, 0u, 0u, 0u};
    GuestImageDescriptor image;
    std::string why;
    if (!decodeGuestImage(tsharp, image, why)) {
        printf("FAIL: real T# did not decode: %s\n", why.c_str());
        return 1;
    }
    expect_u64("T# base", image.base, 0x1f9bf8000ull);
    expect_u32("T# dfmt", image.dfmt, 10u);
    expect_u32("T# nfmt", image.nfmt, 0u);
    expect_u32("T# width", image.width, 1920u);
    expect_u32("T# height", image.height, 1080u);
    expect_u32("T# tile", image.tile, 10u);
    expect_u32("T# type", image.type, 9u);
    expect_u32("T# pitch", image.pitch, 1920u);
    expect_u32("T# dst_sel", image.dst_sel, 0xf2eu);
    if (!guestImageIsDisplay2DThinRGBA8(image)) {
        printf("FAIL: real T# is not Display2DThin RGBA8\n");
        failures++;
    }
    expect_u64("T# span", guestImageSpan(image), 8355840ull);

    /* Real guest S# at SH 0x18: wrap/wrap/wrap, bilinear mag/min, no mip. */
    const uint32_t ssharp[4] = {0x00000000u, 0x00fff000u, 0x01500000u, 0x00000000u};
    GuestSamplerDescriptor sampler;
    if (!decodeGuestSampler(ssharp, sampler, why)) {
        printf("FAIL: real S# did not decode: %s\n", why.c_str());
        return 1;
    }
    expect_u32("S# clamp_x", sampler.clamp_x, 0u);
    expect_u32("S# clamp_y", sampler.clamp_y, 0u);
    expect_u32("S# clamp_z", sampler.clamp_z, 0u);
    expect_u32("S# mag_filter", sampler.mag_filter, 1u);
    expect_u32("S# min_filter", sampler.min_filter, 1u);
    expect_u32("S# mip_filter", sampler.mip_filter, 0u);
    expect_u32("S# max_lod", sampler.max_lod, 0xfffu);

    /* A 256x64 Display2DThin surface is two 128x64 macro tiles.  The display
     * micro-tile order is p0=x0,p1=x1,p2=y0,p3=x2,p4=y1,p5=y2, and the T#
     * dst_sel is B,G,R,A, so raw (R,G,B,A) comes out as (B,G,R,A). */
    GuestImageDescriptor detile = image;
    detile.base = 0;
    detile.width = 256;
    detile.height = 64;
    detile.pitch = 256;
    std::vector<uint8_t> source(guestImageSpan(detile), 0u);
    put_pixel(source, 0, 10, 20, 30, 40);       /* (0,0) */
    put_pixel(source, 4, 11, 21, 31, 41);       /* (1,0): p0 = x0 */
    put_pixel(source, 8, 12, 22, 32, 42);       /* (2,0): p1 = x1 */
    put_pixel(source, 16, 13, 23, 33, 43);      /* (0,1): p2 = y0 */
    put_pixel(source, 256, 14, 24, 34, 44);     /* (8,0): pipe 1 */
    put_pixel(source, 16640, 15, 25, 35, 45);   /* (0,8): pipe 1, bank 8 */
    put_pixel(source, 36864, 16, 26, 36, 46);   /* (128,0): second macro tile, bank 2 */

    std::vector<uint8_t> rgba;
    if (!detileGuestImage(detile, source.data(), source.size(), rgba, why)) {
        printf("FAIL: detile: %s\n", why.c_str());
        return 1;
    }
    expect_rgba(rgba, 256, 0, 0, 30, 20, 10, 40);
    expect_rgba(rgba, 256, 1, 0, 31, 21, 11, 41);
    expect_rgba(rgba, 256, 2, 0, 32, 22, 12, 42);
    expect_rgba(rgba, 256, 0, 1, 33, 23, 13, 43);
    expect_rgba(rgba, 256, 8, 0, 34, 24, 14, 44);
    expect_rgba(rgba, 256, 0, 8, 35, 25, 15, 45);
    expect_rgba(rgba, 256, 128, 0, 36, 26, 16, 46);
    expect_rgba(rgba, 256, 3, 0, 0, 0, 0, 0);

    /* Linear tiles 8/31 use the descriptor pitch and the same component mapping. */
    GuestImageDescriptor linear = detile;
    linear.tile = 8;
    linear.width = 4;
    linear.height = 2;
    linear.pitch = 8;
    std::vector<uint8_t> rows(8u * 2u * 4u, 0u);
    put_pixel(rows, (1u * 8u + 2u) * 4u, 50, 51, 52, 53); /* row 1, col 2 */
    if (!detileGuestImage(linear, rows.data(), rows.size(), rgba, why)) {
        printf("FAIL: linear detile: %s\n", why.c_str());
        return 1;
    }
    expect_rgba(rgba, 4, 2, 1, 52, 51, 50, 53);

    /* The guest's UI atlas as captured at draw time: 4096x4096 BC3, tiling_index 13
     * (Thin1DThin, micro-tiled), data_format 37 (BC3), UNORM.  Micro tiles are 8x8
     * blocks = 32x32 texels = 1024 bytes, Morton-ordered inside, row-major across. */
    const uint32_t bc3_t[8] = {0x01e61380u, 0x02500000u, 0x03ffcfffu, 0x94d00facu,
                               0x01ffe000u, 0u, 0u, 0u};
    GuestImageDescriptor atlas;
    if (!decodeGuestImage(bc3_t, atlas, why)) {
        printf("FAIL: real BC3 T# did not decode: %s\n", why.c_str());
        return 1;
    }
    expect_u32("BC3 width", atlas.width, 4096u);
    expect_u32("BC3 height", atlas.height, 4096u);
    expect_u32("BC3 tile", atlas.tile, 13u);
    expect_u32("BC3 dfmt", atlas.dfmt, 37u);
    expect_u32("BC3 pitch", atlas.pitch, 4096u);
    if (!guestImageIsThin1DBC3(atlas)) {
        printf("FAIL: real BC3 T# is not Thin1DThin BC3\n");
        failures++;
    }
    expect_u64("BC3 span", guestImageSpan(atlas), 4096ull * 4096ull);

    std::vector<uint8_t> bc3_source(guestImageSpan(atlas), 0u);
    auto put_block = [&](size_t offset, uint8_t tag) {
        for (size_t i = 0; i < 16u; i++) bc3_source[offset + i] = static_cast<uint8_t>(tag + i);
    };
    put_block(0, 1);          /* block (0,0): micro 0, inside 0 */
    put_block(48, 21);        /* block (1,1): micro 0, inside 3 */
    put_block(96, 41);        /* block (2,1): micro 0, inside 6 */
    put_block(1024, 61);      /* block (8,0): micro 1 */
    put_block(131072, 81);    /* block (0,8): micro 128 */
    std::vector<uint8_t> bc3_blocks;
    if (!detileGuestImageBC3(atlas, bc3_source.data(), bc3_source.size(), bc3_blocks, why)) {
        printf("FAIL: BC3 detile: %s\n", why.c_str());
        return 1;
    }
    auto expect_block = [&](size_t index, uint8_t tag) {
        for (size_t i = 0; i < 16u; i++) {
            if (bc3_blocks[index * 16u + i] != static_cast<uint8_t>(tag + i)) {
                printf("FAIL: BC3 block %zu byte %zu = %u, want %u\n", index, i,
                       bc3_blocks[index * 16u + i], (unsigned)(uint8_t)(tag + i));
                failures++;
                return;
            }
        }
    };
    expect_block(0, 1);
    expect_block(1024u + 1u, 21);
    expect_block(1024u + 2u, 41);
    expect_block(8, 61);
    expect_block(8u * 1024u, 81);

    /* Texture content hashing: stable for identical bytes, different for a changed byte,
     * and safe for empty, short and unaligned spans. */
    {
        std::vector<uint8_t> a(96u, 0x5au), b(96u, 0x5au);
        for (size_t i = 0; i < a.size(); i++)
            a[i] = static_cast<uint8_t>(i * 37u + 11u);
        b = a;
        const uint64_t ha = guestTextureHash(a.data(), a.size());
        const uint64_t hb = guestTextureHash(b.data(), b.size());
        if (ha != hb || (ha & 1u) == 0u) {
            printf("FAIL: guestTextureHash not stable: 0x%llx vs 0x%llx\n",
                   (unsigned long long)ha, (unsigned long long)hb);
            failures++;
        }
        b[a.size() - 1u] ^= 1u;
        if (guestTextureHash(b.data(), b.size()) == ha) {
            printf("FAIL: guestTextureHash missed a one-byte change\n");
            failures++;
        }
        if (guestTextureHash(a.data(), 0u) != guestTextureHash(nullptr, 0u) ||
            guestTextureHash(a.data(), 1u) != guestTextureHash(a.data(), 1u)) {
            printf("FAIL: guestTextureHash empty/identity check failed\n");
            failures++;
        }
    }

    if (failures) {
        printf("FAILED: guest_texture (%d failure(s))\n", failures);
        return 1;
    }
    printf("PASS: guest_texture\n");
    return 0;
}

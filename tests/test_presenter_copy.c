/* The presenter's copy path: a translated target's B8G8R8A8 bytes become the guest's R,G,B,A
 * scanout rows at the registered pitch, an extent mismatch or missing target leaves the
 * destination untouched, and a successful copy clears the composition's alias record. */
#include "runtime/modules.h"

#include <stdio.h>
#include <string.h>

int main(void)
{
    int ok = 1;

    /* 2x2 target: row 0 blue-ish / green-ish, row 1 red-ish / mixed; distinct alpha values. */
    const uint8_t src[2u * 2u * 4u] = {
        255, 0,   0,   255, /* B=255 G=0 R=0 -> R,G,B,A = 0,0,255,255 */
        0,   255, 0,   128, /* green, alpha 128 */
        0,   0,   255, 64,  /* red, alpha 64 */
        10,  20,  30,  40,  /* -> R,G,B,A = 30,20,10,40 */
    };
    const uint32_t pitch = 12u; /* 2 pixels (8 bytes) + 4 bytes padding per row */
    uint8_t dst[2u * 12u];
    memset(dst, 0xA5, sizeof dst);

    /* 1. Copy with pitch: rows land at the start of each pitch, padding untouched. */
    if (!p2_vo_present_translated_pixels(dst, pitch, 2u, 2u, src, 2u, 2u, 1u)) {
        printf("FAIL: 2x2 copy refused\n");
        ok = 0;
    } else {
        const uint8_t row0[8] = {0, 0, 255, 255, 0, 255, 0, 128};
        const uint8_t row1[8] = {255, 0, 0, 64, 30, 20, 10, 40};
        if (memcmp(dst, row0, 8u) != 0 || memcmp(dst + pitch, row1, 8u) != 0) {
            printf("FAIL: row bytes do not match the R/B-swapped expectation\n");
            ok = 0;
        }
        for (uint32_t y = 0; y < 2u; y++) {
            for (uint32_t x = 8u; x < pitch; x++) {
                if (dst[y * pitch + x] != 0xA5) {
                    printf("FAIL: pitch padding byte at row %u offset %u was written\n", y, x);
                    ok = 0;
                }
            }
        }
        if (ok)
            printf("ok: copy keeps pitch and swaps B8G8R8A8 to R,G,B,A\n");
    }

    /* 2. Extent mismatch and short pitch leave the destination untouched. */
    memset(dst, 0x5A, sizeof dst);
    if (p2_vo_present_translated_pixels(dst, pitch, 3u, 2u, src, 2u, 2u, 1u)) {
        printf("FAIL: copy accepted a 2x2 source for a 3x2 surface\n");
        ok = 0;
    }
    if (p2_vo_present_translated_pixels(dst, pitch, 2u, 2u, src, 2u, 1u, 1u)) {
        printf("FAIL: copy accepted a 2x1 source for a 2x2 surface\n");
        ok = 0;
    }
    if (p2_vo_present_translated_pixels(dst, 4u, 2u, 2u, src, 2u, 2u, 1u)) {
        printf("FAIL: copy accepted a pitch smaller than the row\n");
        ok = 0;
    }
    {
        int intact = 1;
        for (size_t i = 0; i < sizeof dst; i++)
            if (dst[i] != 0x5A)
                intact = 0;
        if (!intact) {
            printf("FAIL: a refused copy modified the destination\n");
            ok = 0;
        }
        if (ok)
            printf("ok: extent mismatch leaves the destination untouched\n");
    }

    /* 3. Alias clear: a recorded alias is dropped by the copy; a refused copy keeps it. */
    {
        static const uint8_t surface[16] = {1};
        uint32_t aw = 0, ah = 0;
        p2_gnm_present_alias_set(2u, surface, 2u, 2u);
        if (p2_gnm_present_alias(2u, &aw, &ah) != surface) {
            printf("FAIL: alias record was not set\n");
            ok = 0;
        }
        if (p2_vo_present_translated_pixels(dst, pitch, 3u, 2u, src, 2u, 2u, 2u)) {
            printf("FAIL: mismatch copy succeeded for the alias test\n");
            ok = 0;
        }
        if (p2_gnm_present_alias(2u, NULL, NULL) != surface) {
            printf("FAIL: a refused copy cleared the alias record\n");
            ok = 0;
        }
        if (!p2_vo_present_translated_pixels(dst, pitch, 2u, 2u, src, 2u, 2u, 2u)) {
            printf("FAIL: valid copy failed for the alias test\n");
            ok = 0;
        }
        if (p2_gnm_present_alias(2u, NULL, NULL) != NULL) {
            printf("FAIL: a successful presenter copy left the alias record set\n");
            ok = 0;
        }
        if (ok)
            printf("ok: presenter copy clears the composition alias record\n");
    }

    /* 4. Missing target and null source fail closed; the destination stays untouched. */
    memset(dst, 0x33, sizeof dst);
    if (p2_vo_present_translated_pixels(dst, pitch, 2u, 2u, NULL, 2u, 2u, 1u)) {
        printf("FAIL: copy accepted a null source\n");
        ok = 0;
    }
    if (p2_vo_present_translated_target(dst, pitch, 2u, 2u, 0x1234000ull, 1u)) {
        printf("FAIL: a missing translated target was presented\n");
        ok = 0;
    }
    {
        int intact = 1;
        for (size_t i = 0; i < sizeof dst; i++)
            if (dst[i] != 0x33)
                intact = 0;
        if (!intact) {
            printf("FAIL: a missing-target or null-source copy modified the destination\n");
            ok = 0;
        }
        if (ok)
            printf("ok: missing target and null source leave the destination untouched\n");
    }

    if (!ok)
        return 1;
    printf("ok: presenter copy keeps pitch and R/B order, refuses mismatch/missing target, clears alias\n");
    return 0;
}

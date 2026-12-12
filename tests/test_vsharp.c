/* The V# descriptor decode, pinned to the descriptors this guest's front end writes.
 *
 * Measured 2026-12-12 (ii), one burst draw's attribute table (`[vsharp]`):
 *
 *   slot 0 (position): base 0x1fb9f8000 stride 32 dfmt 13 nfmt 7 sel 4 5 6 1
 *   slot 1 (UV):       base 0x1fb9f8018 stride 32 dfmt 11 nfmt 7 sel 4 5 0 1
 *   slot 2 (colour):   base 0x1fb9f8010 stride 32 dfmt 10 nfmt 0 sel 4 5 6 7
 *
 * Two facts the decode must keep, because the frame depends on them:
 *
 *  1. the three bases address **fields of one 32-byte record** (+0x00, +0x10, +0x18), so a
 *     decode that rounded a base to the record start would read the position's bytes as the
 *     colour and hand back (0,0,0,1) where the record holds white (0xFFFFFFFF);
 *  2. the base's high byte is in d1, so a base above 4 GiB keeps it instead of wrapping.
 *
 * The encode helper below writes the same GCN packing the guest uses, so the test fails if
 * either side of the read changes.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int p2_vsharp_decode(const uint8_t *tab, unsigned index, uint64_t *base, unsigned *stride,
                     unsigned *nrec, unsigned *nfmt, unsigned *dfmt, unsigned sel[4]);

#define CHECK(c)                                                                   \
    do {                                                                           \
        if (!(c)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);           \
            return 1;                                                              \
        }                                                                          \
    } while (0)

/* Packs one descriptor exactly as the guest does: base in d0 + the high byte of d1, stride in
 * d1 bits 16..29, record count in d2, selects/nfmt/dfmt in d3. */
static void pack(uint8_t *tab, unsigned index, uint64_t base, unsigned stride, unsigned nrec,
                 unsigned nfmt, unsigned dfmt, unsigned s0, unsigned s1, unsigned s2, unsigned s3)
{
    uint32_t d[4];
    d[0] = (uint32_t)base;
    d[1] = (uint32_t)((base >> 32) & 0xFFu) | ((stride & 0x3FFFu) << 16);
    d[2] = nrec;
    d[3] = (s0 & 7u) | ((s1 & 7u) << 3) | ((s2 & 7u) << 6) | ((s3 & 7u) << 9) |
           ((nfmt & 7u) << 12) | ((dfmt & 0xFu) << 15);
    memcpy(tab + (size_t)index * 16u, d, 16u);
}

static int test_attribute_bases(void)
{
    uint8_t tab[16u * 16u];
    memset(tab, 0, sizeof(tab));
    pack(tab, 0u, 0x1fb9f8000ull, 32u, 0u, 7u, 13u, 4u, 5u, 6u, 1u);
    pack(tab, 1u, 0x1fb9f8018ull, 32u, 0u, 7u, 11u, 4u, 5u, 0u, 1u);
    pack(tab, 2u, 0x1fb9f8010ull, 32u, 0u, 0u, 10u, 4u, 5u, 6u, 7u);

    for (unsigned slot = 0; slot < 3u; slot++) {
        uint64_t base = 0;
        unsigned stride = 0, nrec = 1u, nfmt = 9u, dfmt = 9u, sel[4] = {0u, 0u, 0u, 0u};
        CHECK(p2_vsharp_decode(tab, slot, &base, &stride, &nrec, &nfmt, &dfmt, sel) == 1);
        CHECK(stride == 32u);
        CHECK(nrec == 0u);
        CHECK(sel[0] == 4u);
        CHECK(sel[1] == 5u);
        if (slot == 0u) {
            CHECK(base == 0x1fb9f8000ull);
            CHECK(dfmt == 13u);
            CHECK(nfmt == 7u);
            CHECK(sel[2] == 6u);
            CHECK(sel[3] == 1u);
        }
        if (slot == 1u) {
            CHECK(base == 0x1fb9f8018ull);
            CHECK(dfmt == 11u);
            CHECK(sel[2] == 0u);
            CHECK(sel[3] == 1u);
        }
        if (slot == 2u) {
            /* The colour slot: a field offset inside the same record, not the record start. */
            CHECK(base == 0x1fb9f8010ull);
            CHECK(base - 0x1fb9f8000ull == 16u);
            CHECK(dfmt == 10u);
            CHECK(nfmt == 0u);
            CHECK(sel[2] == 6u);
            CHECK(sel[3] == 7u);
        }
    }
    return 0;
}

static int test_high_base_and_empty_slot(void)
{
    uint8_t tab[16u * 16u];
    memset(tab, 0, sizeof(tab));
    /* A base above 4 GiB: the high byte lives in d1 and must not be dropped or wrapped. */
    pack(tab, 3u, 0x17fb9f8000ull, 16u, 4096u, 0u, 4u, 0u, 1u, 2u, 3u);
    uint64_t base = 0;
    unsigned stride = 0, nrec = 0, nfmt = 0, dfmt = 0, sel[4] = {0u, 0u, 0u, 0u};
    CHECK(p2_vsharp_decode(tab, 3u, &base, &stride, &nrec, &nfmt, &dfmt, sel) == 1);
    CHECK(base == 0x17fb9f8000ull);
    CHECK(stride == 16u);
    CHECK(nrec == 4096u);
    CHECK(dfmt == 4u);

    /* An unwritten slot is not a descriptor: 0, not a zero-base read of guest memory. */
    CHECK(p2_vsharp_decode(tab, 4u, &base, &stride, &nrec, &nfmt, &dfmt, sel) == 0);
    /* The table is 16 slots; past it there is no descriptor. */
    CHECK(p2_vsharp_decode(tab, 16u, &base, &stride, &nrec, &nfmt, &dfmt, sel) == 0);
    CHECK(p2_vsharp_decode(NULL, 0u, &base, &stride, &nrec, &nfmt, &dfmt, sel) == 0);
    return 0;
}

static int test_a_null_out_parameter_is_allowed(void)
{
    uint8_t tab[16u * 16u];
    memset(tab, 0, sizeof(tab));
    pack(tab, 2u, 0x1fb9f8010ull, 32u, 0u, 0u, 10u, 4u, 5u, 6u, 7u);
    unsigned dfmt = 0;
    CHECK(p2_vsharp_decode(tab, 2u, NULL, NULL, NULL, NULL, &dfmt, NULL) == 1);
    CHECK(dfmt == 10u);
    return 0;
}

int main(void)
{
    int fail = 0;
    fail |= test_attribute_bases();
    fail |= test_high_base_and_empty_slot();
    fail |= test_a_null_out_parameter_is_allowed();
    if (!fail)
        fprintf(stderr, "test_vsharp: ok\n");
    return fail;
}

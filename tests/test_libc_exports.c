/* The exports this pass added or re-bound, checked at the table and through the
 * handler: a registration under the wrong NID is invisible until the guest calls it,
 * and the value each of these returns is one the engine branches on.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "runtime/modules.h"

/* Not assert(): the build defines NDEBUG. A failing check must fail the test. */
#define CHECK(c)                                                                      \
    do {                                                                              \
        if (!(c)) {                                                                   \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);              \
            return 1;                                                                 \
        }                                                                             \
    } while (0)

/* The signed and unsigned conversions are two different imports with two different
 * NIDs; the runtime used to serve only one entry, named `strtol`, at `_Stoul`'s NID. */
static int test_conversions_are_bound_at_their_imported_nids(void)
{
    const p2_hle_export *signed_entry = p2_hle_lookup("libc", 0x9979718662CD30F8ull);
    const p2_hle_export *unsigned_entry = p2_hle_lookup("libc", 0xCE57C41FC166C940ull);
    CHECK(signed_entry && strcmp(signed_entry->name, "strtol") == 0);
    CHECK(unsigned_entry && strcmp(unsigned_entry->name, "_Stoul") == 0);

    char text[32];
    snprintf(text, sizeof(text), "  -42xyz");
    CHECK((int64_t)signed_entry->fn((uint64_t)(uintptr_t)text, 0, 10, 0, 0, 0) == -42);

    char positive[32];
    snprintf(positive, sizeof(positive), "4294967295!");
    CHECK((uint64_t)unsigned_entry->fn((uint64_t)(uintptr_t)positive, 0, 10, 0, 0, 0) ==
          4294967295ull);

    char hex[32];
    snprintf(hex, sizeof(hex), "0x7f");
    CHECK((uint64_t)unsigned_entry->fn((uint64_t)(uintptr_t)hex, 0, 0, 0, 0, 0) == 127);
    return 0;
}

/* tanf is the one of these the guest already calls (379 times in 20 s), so it is the
 * one where a wrong result silently changes the engine's arithmetic. */
static int test_libm_entries_return_the_host_result(void)
{
    const p2_hle_fp_export *tan_entry = p2_hle_lookup_fp("libc", 0x644E9134BF9E2DB9ull);
    CHECK(tan_entry && strcmp(tan_entry->name, "tanf") == 0);

    p2_hle_fp_args regs;
    memset(&regs, 0, sizeof(regs));
    float angle = 0.5f;
    memcpy(&regs.xmm[0], &angle, sizeof(angle));
    p2_fp_bits out = tan_entry->fn(0, 0, 0, 0, 0, 0, &regs);
    float got = 0.0f;
    memcpy(&got, &out.f0, sizeof(got));
    CHECK(got == tanf(angle));

    const p2_hle_fp_export *pow_entry = p2_hle_lookup_fp("libc", 0xF4B0A3A56C90E597ull);
    CHECK(pow_entry && strcmp(pow_entry->name, "pow") == 0);
    double base = 2.0, exponent = 10.0;
    memset(&regs, 0, sizeof(regs));
    memcpy(&regs.xmm[0], &base, sizeof(base));
    memcpy(&regs.xmm[1], &exponent, sizeof(exponent));
    out = pow_entry->fn(0, 0, 0, 0, 0, 0, &regs);
    double got_pow = 0.0;
    memcpy(&got_pow, &out.f0, sizeof(got_pow));
    CHECK(got_pow == 1024.0);

    /* ldexp takes its exponent in the first integer register, not in an xmm one. */
    const p2_hle_fp_export *ldexp_entry = p2_hle_lookup_fp("libc", 0x927D32898784C600ull);
    CHECK(ldexp_entry && strcmp(ldexp_entry->name, "ldexpf") == 0);
    float one = 1.0f;
    memset(&regs, 0, sizeof(regs));
    memcpy(&regs.xmm[0], &one, sizeof(one));
    out = ldexp_entry->fn(3, 0, 0, 0, 0, 0, &regs);
    float got_ldexp = 0.0f;
    memcpy(&got_ldexp, &out.f0, sizeof(got_ldexp));
    CHECK(got_ldexp == 8.0f);

    /* _FSin and _Sin take a quadrant selector in the first integer register:
     * quadrant 0 is sine, any nonzero quadrant is cosine. The gun's aim update
     * calls _FSin(angle, 0) and _FSin(angle, 1) for its rotation matrix; serving
     * sine for both collapsed the aim vector. */
    const p2_hle_fp_export *fsin_entry = p2_hle_lookup_fp("libc", 0x66D8ECA64250FAFCull);
    CHECK(fsin_entry && strcmp(fsin_entry->name, "_FSin") == 0);
    float fa = 0.5f;
    memset(&regs, 0, sizeof(regs));
    memcpy(&regs.xmm[0], &fa, sizeof(fa));
    out = fsin_entry->fn(0, 0, 0, 0, 0, 0, &regs);
    float got_sin = 0.0f;
    memcpy(&got_sin, &out.f0, sizeof(got_sin));
    CHECK(got_sin == sinf(fa));
    out = fsin_entry->fn(1, 0, 0, 0, 0, 0, &regs);
    float got_cos = 0.0f;
    memcpy(&got_cos, &out.f0, sizeof(got_cos));
    CHECK(got_cos == cosf(fa));

    const p2_hle_fp_export *sin_entry = p2_hle_lookup_fp("libc", 0x7025E353BD99D0ECull);
    CHECK(sin_entry && strcmp(sin_entry->name, "_Sin") == 0);
    double da = 0.5;
    memset(&regs, 0, sizeof(regs));
    memcpy(&regs.xmm[0], &da, sizeof(da));
    out = sin_entry->fn(0, 0, 0, 0, 0, 0, &regs);
    double got_dsin = 0.0;
    memcpy(&got_dsin, &out.f0, sizeof(got_dsin));
    CHECK(got_dsin == sin(da));
    out = sin_entry->fn(1, 0, 0, 0, 0, 0, &regs);
    double got_dcos = 0.0;
    memcpy(&got_dcos, &out.f0, sizeof(got_dcos));
    CHECK(got_dcos == cos(da));
    return 0;
}

/* The RTC tick is microseconds since 0001-01-01, so it must sit one fixed offset
 * above the host's Unix time; the base is what makes a save timestamp portable. */
static int test_rtc_tick_is_microseconds_since_year_one(void)
{
    const p2_hle_export *tick_entry = p2_hle_lookup("libSceRtc", 0xD7C076352D72F545ull);
    const p2_hle_export *res_entry = p2_hle_lookup("libSceRtc", 0x8CC370A98AF847F9ull);
    CHECK(tick_entry && strcmp(tick_entry->name, "sceRtcGetCurrentTick") == 0);
    CHECK(res_entry && strcmp(res_entry->name, "sceRtcGetTickResolution") == 0);
    CHECK(res_entry->fn(0, 0, 0, 0, 0, 0) == 1000000);

    uint64_t *tick = malloc(sizeof(uint64_t));
    CHECK(tick != NULL);
    *tick = 0;
    CHECK(tick_entry->fn((uint64_t)(uintptr_t)tick, 0, 0, 0, 0, 0) == 0);
    uint64_t now = *tick;
    uint64_t unix_now = (uint64_t)time(NULL);
    uint64_t expected = 62135596800000000ull + unix_now * 1000000ull;
    /* One minute of slack: the two clocks are read at different instants. */
    CHECK(now + 60000000ull >= expected);
    CHECK(now <= expected + 60000000ull);

    /* A null out-pointer is the reference's INVALID_POINTER, not a silent success. */
    CHECK(tick_entry->fn(0, 0, 0, 0, 0, 0) == 0x80B50002u);
    free(tick);
    return 0;
}

/* The five GNM exports whose NIDs were one nibble or one byte off: none of them could
 * ever match the image's import, so the guest's call would answer 0 for ever. */
static int test_gnm_entries_match_the_imported_nids(void)
{
    static const struct {
        uint64_t nid;
        const char *name;
    } want[] = {
        {0x5B512D8FF8E55BB6ull, "sceGnmInsertPushMarker"},
        {0x6A3DCBFE26859B29ull, "sceGnmInsertSetColorMarker"},
        {0x454EF891E93F3747ull, "sceGnmLogicalCuMaskToPhysicalCuMask"},
        {0x80E6CE0E58BF387Full, "sceGnmRequestFlipAndSubmitDone"},
        {0x02B4A0FD31A29E19ull, "sceGnmUnmapComputeQueue"},
    };
    for (unsigned i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        const p2_hle_export *e = p2_hle_lookup("libSceGnmDriver", want[i].nid);
        CHECK(e != NULL);
        CHECK(strcmp(e->name, want[i].name) == 0);
    }
    return 0;
}

/* _Iswctype takes Dinkumware's class numbers (1..12), not the BSD bitmask.
 * Descriptor 9 is space: the XML parser asks it about every character, and a
 * BSD _U|_S mask made capitals test as whitespace, stripping them from every
 * localized label (B63). */
static int test_iswctype_uses_dinkumware_class_numbers(void)
{
    const p2_hle_export *e = p2_hle_lookup("libc", 0x0B25ECDA5FF590D0ull);
    CHECK(e && strcmp(e->name, "_Iswctype") == 0);
    CHECK(e->fn(' ', 9, 0, 0, 0, 0) != 0);
    CHECK(e->fn('\t', 9, 0, 0, 0, 0) != 0);
    CHECK(e->fn('\n', 9, 0, 0, 0, 0) != 0);
    CHECK(e->fn('P', 9, 0, 0, 0, 0) == 0);
    CHECK(e->fn('A', 9, 0, 0, 0, 0) == 0);
    CHECK(e->fn('z', 9, 0, 0, 0, 0) == 0);
    CHECK(e->fn('0', 9, 0, 0, 0, 0) == 0);
    CHECK(e->fn(0xa9, 9, 0, 0, 0, 0) == 0);
    CHECK(e->fn('A', 10, 0, 0, 0, 0) != 0);
    CHECK(e->fn('a', 10, 0, 0, 0, 0) == 0);
    CHECK(e->fn('a', 6, 0, 0, 0, 0) != 0);
    CHECK(e->fn('7', 4, 0, 0, 0, 0) != 0);
    CHECK(e->fn('f', 11, 0, 0, 0, 0) != 0);
    CHECK(e->fn('g', 11, 0, 0, 0, 0) == 0);
    CHECK(e->fn('!', 8, 0, 0, 0, 0) != 0);
    CHECK(e->fn('A', 8, 0, 0, 0, 0) == 0);
    CHECK(e->fn('\t', 12, 0, 0, 0, 0) != 0);
    CHECK(e->fn(' ', 12, 0, 0, 0, 0) != 0);
    CHECK(e->fn('\n', 12, 0, 0, 0, 0) == 0);
    CHECK(e->fn('A', 99, 0, 0, 0, 0) == 0);
    return 0;
}

int main(void)
{
    if (test_conversions_are_bound_at_their_imported_nids() ||
        test_libm_entries_return_the_host_result() ||
        test_rtc_tick_is_microseconds_since_year_one() ||
        test_gnm_entries_match_the_imported_nids() ||
        test_iswctype_uses_dinkumware_class_numbers())
        return 1;
    printf("libc_exports: 5 test(s) passed\n");
    return 0;
}

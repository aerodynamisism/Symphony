/* The libc formatter the guest calls, checked at the sizes the archive's two
 * 156-character resource names need. The registration path builds "<name>|<id>"
 * into a 160-byte buffer, so a formatter that loses or miscounts bytes at
 * 155..161 would make two different names compare equal upstream. This test
 * pins the contract at exactly those sizes: the return value is the length the
 * whole string needs (as C99 requires), the buffer holds min(cap-1, needed)
 * characters plus a terminator, and the prefix is byte-identical to the
 * expected text. */
#include "runtime/modules.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#define SNPRINTF_NID 0xBB45CEB2E3A63B37ull
#define VSNPRINTF_NID 0x43657E8AABE3802Dull

static int failures;

static void check(int cond, const char *what, size_t cap)
{
    if (!cond) {
        printf("FAIL %s at cap %zu\n", what, cap);
        failures++;
    }
}

/* h_vsnprintf takes the guest's `va_list *`, so the call has to go through a real
 * varargs frame here rather than a fabricated list. */
static uint64_t call_vsnprintf(const p2_hle_export *e, char *dst, size_t cap, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    uint64_t n = e->fn((uint64_t)(uintptr_t)dst, (uint64_t)cap, (uint64_t)(uintptr_t)fmt,
                       (uint64_t)(uintptr_t)&ap, 0, 0);
    va_end(ap);
    return n;
}

int main(void)
{
    /* The runtime echoes the guest's formatted lines as [game]; silence that here so a
     * passing test prints one line. */
    if (!freopen("/dev/null", "w", stderr))
        return 1;

    /* A guest-shaped buffer: p2_hle_guest_pointer accepts any mapped page outside
     * the image, which is how the runtime treats worker stacks. */
    void *page = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) {
        printf("FAIL mmap\n");
        return 1;
    }
    char *buf = (char *)page;
    char *src = buf + 4096;

    /* The longest name the dump registers is 156 characters; the id adds "|1080". */
    for (int len = 100; len <= 156; len++) {
        memset(src, 'A', 156);
        src[len] = 0;
        for (char *p = src; *p; p++)
            *p = (char)('a' + ((p - src) % 26));

        char expect[512];
        int need = snprintf(expect, sizeof(expect), "%s|%d", src, 1080);
        check(need == len + 5, "expected length", (size_t)len);

        const p2_hle_export *sn = p2_hle_lookup("libc", SNPRINTF_NID);
        const p2_hle_export *vs = p2_hle_lookup("libc", VSNPRINTF_NID);
        check(sn && vs, "exports present", (size_t)len);
        if (!sn || !vs)
            break;

        /* The sizes the guest's 160-byte buffer actually produces. */
        for (size_t cap = 155; cap <= 165; cap++) {
            memset(buf, 0x7f, cap + 8);
            uint64_t got = sn->fn((uint64_t)(uintptr_t)buf, (uint64_t)cap, (uint64_t)(uintptr_t)"%s|%d",
                                  (uint64_t)(uintptr_t)src, 1080, 0);
            size_t kept = (size_t)need < cap - 1 ? (size_t)need : cap - 1;
            check(got == (uint64_t)need, "snprintf returns the untruncated length", cap);
            check(memcmp(buf, expect, kept) == 0, "snprintf prefix is exact", cap);
            check(buf[kept] == 0, "snprintf terminates inside the buffer", cap);
            check(buf[kept + 1] == 0x7f, "snprintf writes nothing past the terminator", cap);

            memset(buf, 0x7f, cap + 8);
            got = call_vsnprintf(vs, buf, cap, "%s|%d", src, 1080);
            check(got == (uint64_t)need, "vsnprintf returns the untruncated length", cap);
            check(memcmp(buf, expect, kept) == 0, "vsnprintf prefix is exact", cap);
            check(buf[kept] == 0, "vsnprintf terminates inside the buffer", cap);
            check(buf[kept + 1] == 0x7f, "vsnprintf writes nothing past the terminator", cap);
        }
    }

    /* The new printf-family path reads the guest's arguments in ABI order, so the
     * shapes the guest uses are pinned byte-for-byte here. Each case builds the
     * expected text with the host formatter and compares the whole buffer. */
    {
        struct { const char *fmt; uint64_t a, b, c; const char *expect; } cases[] = {
            {"%s|%d", (uint64_t)(uintptr_t)src, 1080, 0, NULL},
            {"%s", (uint64_t)(uintptr_t)src, 0, 0, NULL},
            {"[%10s]", (uint64_t)(uintptr_t)"abc", 0, 0, "[       abc]"},
            {"[%-6d]", 42, 0, 0, "[42    ]"},
            {"[%08x]", 0x1234, 0, 0, "[00001234]"},
            {"%p", 0x1234, 0, 0, "0x1234"},
            {"[%5.2s]", (uint64_t)(uintptr_t)"abcdef", 0, 0, "[   ab]"},
            {"100%%", 0, 0, 0, "100%"},
            {"%s", 0, 0, 0, "(null)"},
            {"%d", (uint64_t)-7, 0, 0, "-7"},
            /* "%u" with no length modifier is an unsigned int, which is the C99 rule
             * and what the guest's own libc does; "%lu" is the full width. */
            {"%u", (uint64_t)-1, 0, 0, "4294967295"},
            {"%lu", (uint64_t)-1, 0, 0, "18446744073709551615"},
            {"%x", (uint64_t)0xdeadbeefull, 0, 0, "deadbeef"},
            {"%c", 'Z', 0, 0, "Z"},
            {"%*d", 5, 7, 0, "    7"},
            {"%.3d", 7, 0, 0, "007"},
            {"%ld", (uint64_t)1234567890123ll, 0, 0, "1234567890123"},
            {"%hd", (uint64_t)70000, 0, 0, "4464"},
            {"%hhu", (uint64_t)300, 0, 0, "44"},
        };
        src[0] = 'n'; src[1] = 'm'; src[2] = 0;
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            char expect[512];
            if (cases[i].expect)
                snprintf(expect, sizeof(expect), "%s", cases[i].expect);
            else if (!strcmp(cases[i].fmt, "%s|%d"))
                snprintf(expect, sizeof(expect), "%s|%d", ((char *)src), 1080);
            else if (!strcmp(cases[i].fmt, "%s"))
                snprintf(expect, sizeof(expect), "%s", ((char *)src));
            else
                snprintf(expect, sizeof(expect), "%s", "");
            memset(buf, 0x5a, 64);
            int got = p2_format_snprintf(buf, 64, cases[i].fmt, cases[i].a, cases[i].b, cases[i].c);
            int ok = got == (int)strlen(expect) && !strcmp(buf, expect);
            if (!ok) {
                printf("FAIL printf case %zu \"%s\": got \"%s\" (%d) want \"%s\" (%zu)\n", i,
                       cases[i].fmt, buf, got, expect, strlen(expect));
                failures++;
            }
        }
        /* A floating-point conversion takes its value from xmm, as the guest's
         * `%al`-counted vector arguments do. */
        p2_va va;
        memset(&va, 0, sizeof(va));
        double dv = 0.5;
        memcpy(&va.xmm[0], &dv, sizeof(dv));
        va.fp_args = 1;
        int got = p2_vformat(buf, 64, "[%.2f]", &va);
        if (got != 6 || strcmp(buf, "[0.50]")) {
            printf("FAIL printf float: got \"%s\" (%d)\n", buf, got);
            failures++;
        }
    }

    munmap(page, 1 << 20);
    printf("format: %s\n", failures ? "FAILED" : "ok (sizes 155..165, names 100..156, printf shapes)");
    return failures ? 1 : 0;
}

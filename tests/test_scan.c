/* The live-reference scan behind `P2_SCAN_FN`, at the level that made it necessary.
 *
 * The loader applies RELA relocations to its own copy of the image, so a table that the file image
 * leaves as zeros can hold a real function pointer at run time. "Which table references this
 * function" therefore has to be answered by scanning the *loaded* image, and that scan is the whole
 * of the answer: if no word equals the address, nothing can call it through a pointer table.
 *
 * The scan reads through a caller-supplied reader so it can be exercised here against a plain
 * buffer instead of a running guest. */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

unsigned p2_scan_guest_words(uint64_t lo, uint64_t hi, uint64_t want,
                             int (*read)(uint64_t, uint64_t *, void *), void *ctx,
                             uint64_t *hits, unsigned max);

int p2_code_count_format(char *out, size_t cap, unsigned hits, unsigned long long guest,
                         unsigned limit, unsigned long long last_rdi);

int p2_code_count_page_format(char *out, size_t cap, unsigned long long page,
                              unsigned offtarget);

int p2_code_count_crossing(unsigned long long ip, unsigned long long fault,
                           unsigned long long page);

#define BASE 0x1000u
#define LEN  0x80u

static unsigned char g_buf[LEN];

static int read_buf(uint64_t addr, uint64_t *out, void *ctx)
{
    (void)ctx;
    if (addr < BASE || addr + 8u > (uint64_t)BASE + LEN)
        return 0;
    memcpy(out, g_buf + (addr - BASE), sizeof(*out));
    return 1;
}

static void put(uint64_t off, uint64_t v)
{
    memcpy(g_buf + off, &v, sizeof(v));
}

int main(void)
{
    int fail = 0;
    uint64_t hits[4] = { 0, 0, 0, 0 };

#define CHECK(cond, what)                                                              \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            printf("FAIL %s\n", what);                                                 \
            fail = 1;                                                                  \
        }                                                                              \
    } while (0)

    /* One reference, at a known slot. */
    memset(g_buf, 0, sizeof(g_buf));
    put(0x18, 0x40353960ull);
    unsigned n = p2_scan_guest_words(BASE, BASE + LEN, 0x40353960ull, read_buf, NULL, hits, 4);
    CHECK(n == 1, "a single reference is found");
    CHECK(hits[0] == BASE + 0x18u, "the hit address is the slot that holds it");

    /* A near miss must not match: the scan compares whole words, not ranges. */
    put(0x18, 0x40353961ull);
    n = p2_scan_guest_words(BASE, BASE + LEN, 0x40353960ull, read_buf, NULL, hits, 4);
    CHECK(n == 0, "an adjacent address is not a reference");

    /* Duplicates are counted, and `max` only bounds what is written back. */
    memset(g_buf, 0, sizeof(g_buf));
    put(0x00, 0x40353960ull);
    put(0x40, 0x40353960ull);
    put(0x48, 0x40353960ull);
    memset(hits, 0, sizeof(hits));
    n = p2_scan_guest_words(BASE, BASE + LEN, 0x40353960ull, read_buf, NULL, hits, 2);
    CHECK(n == 3, "every reference is counted");
    CHECK(hits[0] == BASE + 0x00u && hits[1] == BASE + 0x40u, "at most `max` are written back");
    CHECK(hits[2] == 0 && hits[3] == 0, "slots past `max` are left alone");

    /* A reader that cannot supply the word is skipped, not treated as a zero. */
    n = p2_scan_guest_words(BASE + LEN, BASE + LEN + 0x40u, 0x0ull, read_buf, NULL, hits, 4);
    CHECK(n == 0, "unreadable addresses contribute nothing");

    /* A NULL hit array measures without recording. */
    n = p2_scan_guest_words(BASE, BASE + LEN, 0x40353960ull, read_buf, NULL, NULL, 0);
    CHECK(n == 3, "counting works without a hit array");

    /* The repeatable fetch probe's summary must always state its count, zero included: a run that
     * ends while a thread is still executing inside the fetch-protected page used to lose the
     * summary entirely, and a lost summary reads exactly like a function that never ran
     * (2026-12-09, pages 0x40346000 and 0x40347000). The wording is what the log is read for. */
    {
        char buf[192];
        int n2 = p2_code_count_format(buf, sizeof(buf), 0u, 0x3470cdull, 4096u, 0x7f00ull);
        CHECK(n2 > 0, "a zero is still a reportable count");
        CHECK(strstr(buf, "[gate] code count summary: 0 hit(s) at guest 0x3470cd") != NULL,
              "the count and the guest address are stated");
        CHECK(strstr(buf, "(limit 4096, last rdi 0x7f00)") != NULL,
              "the limit and the last rdi are stated");
        CHECK(buf[strlen(buf) - 1] == '\n', "the line ends with a newline");
        char small[8];
        CHECK(p2_code_count_format(small, sizeof(small), 1u, 0x1ull, 1u, 0x0ull) >= 0 &&
                  strlen(small) < sizeof(small),
              "a short buffer is truncated, not overrun");
        CHECK(p2_code_count_format(NULL, 16u, 1u, 0x1ull, 1u, 0x0ull) == 0,
              "no buffer writes nothing");
    }
    /* An instruction that starts in the page before the armed page and crosses into it faults
     * at the page's first byte while RIP is still outside the page. The handler must recognise
     * that fetch and step it instead of letting it end the run: `P2_CODE_COUNT=406d07e0` died
     * with exit 139 at 0x406d0000 from RIP 0x406cfffe, and its zero was then read as "never
     * ran" (2026-12-10). */
    {
        const unsigned long long page = 0x406d0000ull;
        CHECK(p2_code_count_crossing(0x406cfffeull, 0x406d0000ull, page) == 1,
              "a fetch that crosses into the page is recognised");
        CHECK(p2_code_count_crossing(0x406d07e0ull, 0x406d0000ull, page) == 0,
              "a fetch inside the page is a hit, not a crossing");
        CHECK(p2_code_count_crossing(0x406cfffeull, 0x406cffffull, page) == 0,
              "a fault outside the page is not a crossing");
        CHECK(p2_code_count_crossing(0x406cfffeull, 0x406d0000ull, 0ull) == 0,
              "no armed page means no crossing");
        CHECK(p2_code_count_crossing(page, 0x406d0000ull, page) == 0,
              "the page's first byte is inside it");
        CHECK(p2_code_count_crossing(page + 0x1000ull, 0x406d0000ull, page) == 1,
              "the byte after the page is outside it");
    }
    /* A zero hit count means "never ran" only if the trap was in force. A fault elsewhere on the
     * armed page proves it was, and the page line must say which of the two a zero is: a false
     * zero read as "the function never runs" sent two passes after a guest that was running
     * (2026-12-10, 0x402fb300: count 0, `P2_BREAK_GUEST` hits). */
    {
        char buf[256];
        CHECK(p2_code_count_page_format(buf, sizeof(buf), 0x40300000ull, 605u) > 0,
              "the page line is formatted");
        CHECK(strstr(buf, "code count page 0x40300000: 605 fault(s) elsewhere") != NULL,
              "the page's own fault count is stated");
        CHECK(strstr(buf, "in force and the count above is measured") != NULL,
              "faults elsewhere make the zero a measured zero");
        p2_code_count_page_format(buf, sizeof(buf), 0x402fb000ull, 0u);
        CHECK(strstr(buf, "check P2_BREAK_GUEST") != NULL,
              "a page with no fault and no hit warns instead of claiming a zero");
        CHECK(p2_code_count_page_format(NULL, 16u, 1ull, 0u) == 0,
              "no buffer writes nothing");
    }

    if (!fail)
        printf("scan: ok\n");
    return fail;
}

/* Which guest slot holds a given code address.
 *
 * A function with no `call` in the flat disassembly is reached through a pointer, and the pointer is
 * written by a RELA relocation whose addend is an offset from the guest's image base. This test runs
 * the scanner over the *real* relocation record a run printed
 * (`out/logs/gz1.log` / the `P2_RELA_DUMP=1` run): r_offset 0xc51640, type 8 (R_X86_64_RELATIVE),
 * addend 0xd32ed0, which is guest 0x40d32ed0. The control is a record whose addend differs.
 */

#include "loader/dynlib.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "rela_ref: FAILED: %s (line %d)\n", what, __LINE__);                    \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

static void put64(uint8_t *at, uint64_t v)
{
    memcpy(at, &v, 8);
}

int main(void)
{
    /* Two entries: the measured one, and a control with a different addend. */
    /* `rela` is an offset into `data`, as it is in the module, so the table starts at 16. */
    uint8_t rela[64];
    memset(rela, 0, sizeof(rela));
    put64(rela + 16, 0xc51640ull);                                 /* r_offset, measured */
    put64(rela + 24, (uint64_t)8u);                                /* R_X86_64_RELATIVE */
    put64(rela + 32, 0xd32ed0ull);                                 /* r_addend, measured */
    put64(rela + 40, 0x40c23170ull);                               /* r_offset, measured slot */
    put64(rela + 48, (uint64_t)8u);
    put64(rela + 56, 0x3153f0ull);                                 /* a different target */

    p2_dynlib dl;
    memset(&dl, 0, sizeof(dl));
    dl.data = rela;
    dl.size = sizeof(rela);
    dl.rela = 16;
    dl.relasz = 48;
    dl.relaent = 24;

    uint64_t slots[4] = {0, 0, 0, 0};
    unsigned n = p2_dynlib_find_reference(&dl, 0, 0xd32ed0ull, slots, 4);
    CHECK(n == 1, "the measured addend finds exactly one slot");
    CHECK(slots[0] == 0xc51640ull, "the slot is the measured r_offset");

    n = p2_dynlib_find_reference(&dl, 0, 0x3153f0ull, slots, 4);
    CHECK(n == 1 && slots[0] == 0x40c23170ull, "the second measured addend finds its own slot");

    n = p2_dynlib_find_reference(&dl, 0, 0x3111f0ull, slots, 4);
    CHECK(n == 0, "an addend nothing holds finds no slot");

    n = p2_dynlib_find_reference(&dl, 0, 0xd32ed0ull, NULL, 0);
    CHECK(n == 1, "a NULL slot buffer still counts the matches");

    p2_dynlib empty;
    memset(&empty, 0, sizeof(empty));
    CHECK(p2_dynlib_find_reference(&empty, 0, 0xd32ed0ull, slots, 4) == 0,
          "a module with no RELA table answers nothing");
    CHECK(p2_dynlib_find_reference(NULL, 0, 0xd32ed0ull, slots, 4) == 0, "a NULL module is refused");

    return g_failures ? 1 : (printf("rela_ref: ok\n"), 0);
}

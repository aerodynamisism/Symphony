/* The loader's data-import pass must honour the RELA addend.
 *
 * Measured on the shipping image (2026-12-13 (jr)): the C++ RTTI objects are
 * relocated with `R_X86_64_64`, `r_addend = 0x10`, against
 * `_ZTVN10__cxxabiv1...E`. The addend is the Itanium address point; the guest
 * does not add it itself, and the static type_info's vptr is exactly the slot
 * the relocation writes. Writing the bare host symbol there made every vptr
 * point 16 bytes before its vtable, so a guest `__dynamic_cast` dispatched
 * through the vtable's typeinfo word and the host `__do_upcast` faulted.
 *
 * The test builds a minimal module by hand: one STT_OBJECT symbol whose name
 * is a NID record, one `R_X86_64_64` slot with the measured addend, and one
 * `GLOB_DAT` control. It checks the value the guest would read at each slot.
 */

#include "loader/dynlib.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "data_slot_addend: FAILED: %s (line %d)\n", what, __LINE__);            \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

static void put64(uint8_t *at, uint64_t v)
{
    memcpy(at, &v, 8);
}

static int fake_lookup(const char *library, uint64_t nid, uint64_t *address)
{
    (void)nid;
    if (strcmp(library, "libc") != 0)
        return 0;
    /* Inside the guest image the loader prints host-object slots relative to, so the
     * test does not emit the informational host-object line. */
    *address = 0x40012340u;
    return 1;
}

int main(void)
{
    uint8_t data[0x400];
    memset(data, 0, sizeof(data));
    const uint64_t strtab = 0x200, symtab = 0x100, rela = 0x40;

    /* "hash#lib#module": twelve base64 characters, then the one-character indices. */
    strcpy((char *)(data + strtab), "AAAAAAAAAAAA#A#A");
    strcpy((char *)(data + strtab + 0x20), "libc");

    /* Symbol 1 is an object; its st_name is zero and points at the record above. */
    data[symtab + 24 + 4] = 1; /* st_info low nibble = STT_OBJECT */

    p2_dynlib dl;
    memset(&dl, 0, sizeof(dl));
    dl.data = data;
    dl.size = sizeof(data);
    dl.strtab = strtab;
    dl.strsz = 0x40;
    dl.symtab = symtab;
    dl.syment = 24;
    dl.symtabsz = 48;
    dl.rela = rela;
    dl.relasz = 24;
    dl.relaent = 24;
    dl.import_lib_count = 1;
    dl.import_libs[0].id = 0; /* the alphabet's first character, 'A' */
    dl.import_libs[0].name_off = 0x20;

    uint8_t image[0x100];
    memset(image, 0, sizeof(image));
    /* The loader's host-object line compares against guest base + span; a span that covers
     * the fake symbol keeps the test's output quiet. Only r_offset is bounds-checked. */
    const uint64_t span = 0x20000;
    unsigned unresolved = 99;

    /* The measured case: R_X86_64_64, addend 0x10. */
    put64(data + rela + 0, 0x20);
    put64(data + rela + 8, ((uint64_t)1 << 32) | 1);
    put64(data + rela + 16, 0x10);
    unsigned n = p2_dynlib_apply_data_slots(&dl, image, span, fake_lookup, &unresolved);
    CHECK(n == 1, "the R_X86_64_64 data slot resolves");
    CHECK(unresolved == 0, "and nothing is left unresolved");
    CHECK(*(uint64_t *)(image + 0x20) == 0x40012350ull,
          "the slot holds S + A (0x40012340 + 0x10), the Itanium vtable address point");

    /* GLOB_DAT is S by the ELF ABI: the addend must not be applied. */
    memset(image, 0, sizeof(image));
    put64(data + rela + 0, 0x28);
    put64(data + rela + 8, ((uint64_t)1 << 32) | 6);
    put64(data + rela + 16, 0x10);
    unresolved = 99;
    n = p2_dynlib_apply_data_slots(&dl, image, span, fake_lookup, &unresolved);
    CHECK(n == 1, "the GLOB_DAT slot resolves");
    CHECK(*(uint64_t *)(image + 0x28) == 0x40012340ull,
          "a GLOB_DAT slot holds S, not S + A");

    /* An object the runtime does not export stays a thunk and is counted. */
    memset(image, 0, sizeof(image));
    dl.import_lib_count = 0;
    unresolved = 0;
    n = p2_dynlib_apply_data_slots(&dl, image, span, fake_lookup, &unresolved);
    CHECK(n == 0, "a symbol with no library does not resolve");
    CHECK(unresolved == 1, "and is reported once");

    return g_failures ? 1 : (printf("data_slot_addend: ok\n"), 0);
}

/* Sony's .sce_dynlib_data segment: the tables a PS4 dynamic loader needs.
 *
 * The segment is not covered by a PT_LOAD, so its content is only reachable
 * through the SELF entry that carries it. Inside it, the dynamic table gives
 * *offsets within the segment* for the string table, the symbol table, the PLT
 * relocations and the RELA relocations, plus one DT_SCE_IMPORT_LIB entry per
 * imported library. Each symbol name is not a name at all but a PS4 NID record:
 * twelve base64 characters of SHA-1 hash, then '#' library '#' module, where the
 * library and module are indices into that same table, one character each from
 * the alphabet A-Za-z0-9+-.
 *
 * Everything here is read from the game's own file; nothing is assumed about
 * which libraries or functions a title imports.
 */
#ifndef P2_LOADER_DYNLIB_H
#define P2_LOADER_DYNLIB_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define P2_DL_MAX_IMPORT_LIBS 64

typedef struct {
    uint16_t id;
    uint32_t name_off;
} p2_dl_lib;

typedef struct {
    uint8_t *data;   /* the whole segment, in host memory */
    uint64_t size;
    uint64_t strtab, strsz;
    uint64_t symtab, syment, symtabsz;
    uint64_t jmprel, jmprelsz, jmpent;
    uint64_t rela, relasz, relaent;
    /* The module's own initialisation metadata (DT_INIT, DT_INIT_ARRAY, DT_INIT_ARRAYSZ). The values
     * are offsets inside the segment, so the guest addresses are image base + value. */
    uint64_t init_fn, init_array, init_array_sz;
    unsigned import_lib_count;
    p2_dl_lib import_libs[P2_DL_MAX_IMPORT_LIBS];
} p2_dynlib;

/* The GOT slot that PLT entry `index` is supposed to use, or 0 when the index is
 * past the table. The stub patcher uses this to tell a real import stub from a
 * code sequence that merely looks like one: for a real stub, the `push index`
 * immediate names a PLT entry whose relocation points at the slot the stub jumps
 * through. */
int p2_dynlib_plt_slot(const p2_dynlib *dl, unsigned index, uint64_t *r_offset);

/* Reads the segment from the container. Returns 0 on success. */
int p2_dynlib_read(FILE *file, uint64_t file_base, uint64_t file_size, p2_dynlib *out, char *err,
                   size_t err_len);
void p2_dynlib_free(p2_dynlib *dl);

/* Describes PLT relocation `index` (the ordinal a PS4 import stub pushes) as the
 * library that provides it and its NID. Returns 0 on success. */
int p2_dynlib_describe_import(const p2_dynlib *dl, unsigned index, char *lib, size_t lib_len,
                              uint64_t *nid, char *nid_text, size_t nid_text_len);

/* Same as p2_dynlib_describe_import, for a dynamic symbol index. */
int p2_dynlib_describe_symbol(const p2_dynlib *dl, unsigned sym, char *lib, size_t lib_len,
                              uint64_t *nid, char *nid_text, size_t nid_text_len);

/* Gives every import that a GOT slot points at but no stub covers a thunk of its
 * own: `mov eax, 0x80000000|symbol ; jmp dispatcher`, allocated in `area`. The
 * slot then self-identifies instead of staying NULL, which is what a NULL slot
 * costs the guest: an indirect call into address 0.
 * Returns the number of slots filled. */
unsigned p2_dynlib_patch_got(p2_dynlib *dl, uint8_t *image, uint64_t span, uint8_t *area,
                             size_t area_size, uint64_t dispatcher);

/* A PLT slot that no stub was linked for still holds the lazy-binding pointer
 * the linker left there: the guest address of the `push index` tail inside a
 * stub (stub + 6). Since the image is loaded at a bias, that value has to become
 * a host address, and the only place worth arriving at is the patched stub's
 * start (`mov eax, index ; jmp dispatcher`). This rebases those slots onto their
 * stub and returns how many it fixed. Without it the guest jumps through such a
 * slot into unmapped low memory: SIGSEGV at the raw guest address. */
unsigned p2_dynlib_rebase_lazy_got(const p2_dynlib *dl, uint8_t *image, uint64_t span,
                                   uint64_t stub_lo, uint64_t stub_hi);

/* A GOT slot for an import of type STT_OBJECT (or TLS) is not a code pointer: the
 * guest loads the slot to get the object's *address* and reads through it. The
 * thunk p2_dynlib_patch_got installs (`mov eax, tag ; jmp dispatcher`) is only
 * correct for a symbol the guest calls, so dereferencing an object slot that way
 * hands the guest the thunk's own bytes. Measured 2026-12-06: libc's
 * `_ZNSt13_Regex_traitsIwE6_NamesE` (NID 0xC6C44DEA0531FC31) is an 8-byte object,
 * its slot held `b8 79 01 00 e9 ...`, and `mov (%rax),%r15` at guest 0x82af4a read
 * those bytes as a pointer and faulted.
 *
 * `lookup` answers 1 and stores the host address of the object itself when the
 * runtime implements it; the slot then holds what the linker's own GLOB_DAT would. */
typedef int (*p2_dynlib_data_lookup)(const char *library, uint64_t nid, uint64_t *address);

/* Fills every object/TLS GOT slot the lookup resolves, and names (once per
 * symbol) the ones it does not, which keep their thunk. Function slots are left
 * to p2_dynlib_patch_got. `unresolved` reports how many object slots stayed a
 * thunk. Returns the number of slots given a real object address. */
unsigned p2_dynlib_apply_data_slots(const p2_dynlib *dl, uint8_t *image, uint64_t span,
                                    p2_dynlib_data_lookup lookup, unsigned *unresolved);

/* Applies the RELA relocations to a copy of the image that sits at `image`
 * (host address of guest 0). Types seen in retail titles: RELATIVE, R_X86_64_64,
 * GLOB_DAT and JUMP_SLOT. Symbols that the image does not define stay zero until
 * the import behind them is implemented. Returns the number applied. */
unsigned p2_dynlib_apply_rela(const p2_dynlib *dl, uint8_t *image, uint64_t span);

/* The guest slots (image base + r_offset) of the RELATIVE relocations whose addend is `target`.
 * A function with no `call` is reached through a pointer, and the pointer is a relocation, so this
 * is how such a function's owner is found. Returns the count of matches, filling up to `cap`. */
unsigned p2_dynlib_find_reference(const p2_dynlib *dl, uint64_t image_base, uint64_t target,
                                  uint64_t *slots, unsigned cap);

/* Points GOT slots at the import stubs, so an indirect call through the GOT
 * reaches the same dispatcher a direct call to the stub does. `slots` and
 * `stubs` are host addresses (paired) for every patched stub. This runs after
 * the stubs are patched and after p2_dynlib_apply_rela, and covers both the PLT
 * slots (from DT_SCE_JMPREL) and data/function imports of the same symbol
 * (GLOB_DAT, R_X86_64_64). Returns the number of slots linked. */
unsigned p2_dynlib_link_got(const p2_dynlib *dl, uint8_t *image, uint64_t span, const uint64_t *slots,
                            const uint64_t *stubs, unsigned count);

#endif /* P2_LOADER_DYNLIB_H */

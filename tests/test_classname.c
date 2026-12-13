/* The RTTI class-name reader (src/runtime/modules/p2rtti.c), against a fake address space.
 *
 * The reader is the whole contract: `[vtable - 8]` is the type_info, `[type_info + 8]` the
 * name pointer, and the name is ASCII. The cases below are the ones a live guest image
 * actually produces - a vtable with no type_info, a type_info whose name word is not in the
 * image, a name that is not printable - plus the truncation the caller's buffer imposes.
 */

#include "runtime/modules.h"

#include <stdio.h>
#include <string.h>

static unsigned char g_mem[0x4000];
static int g_fail_at = -1; /* the offset a read must fail at, or -1 */
static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "classname: FAILED: %s (line %d)\n", what, __LINE__);                  \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

static void put_qword(unsigned at, uint64_t v)
{
    memcpy(g_mem + at, &v, sizeof(v));
}

static void put_text(unsigned at, const char *s)
{
    memcpy(g_mem + at, s, strlen(s) + 1u);
}

/* The guest image's read: an address in the fake space, refused where the image is not. */
static int fake_read(void *ctx, uint64_t addr, void *dst, size_t n)
{
    (void)ctx;
    if (g_fail_at >= 0 && addr == (uint64_t)g_fail_at)
        return 0;
    if (addr + n > sizeof(g_mem))
        return 0;
    memcpy(dst, g_mem + addr, n);
    return 1;
}

int main(void)
{
    memset(g_mem, 0, sizeof(g_mem));

    /* A real layout: vtable 0x1000, type_info 0x2000, name at 0x2100. */
    put_qword(0x1000 - 8, 0x2000);
    put_qword(0x2000 + 8, 0x2100);
    put_text(0x2100, "20TitleStateController");

    uint64_t ti = 0;
    char name[64];
    CHECK(p2_rtti_class_name(fake_read, NULL, 0x1000, &ti, name, sizeof(name)) == 1,
          "a real vtable yields a name");
    CHECK(strcmp(name, "20TitleStateController") == 0, "the name is the string at [type_info+8]");
    CHECK(ti == 0x2000, "the type_info pointer is reported");

    /* A vtable below 8 has no room for its type_info word. */
    CHECK(p2_rtti_class_name(fake_read, NULL, 4, NULL, name, sizeof(name)) == 0,
          "a vtable under 8 is refused");
    CHECK(name[0] == '\0', "a refused vtable leaves an empty name");

    /* No type_info at all (the word is zero): not a C++ object. */
    put_qword(0x1800 - 8, 0);
    CHECK(p2_rtti_type_info(fake_read, NULL, 0x1800, &ti) == 0, "a zero type_info word is refused");

    /* A type_info outside the image. */
    put_qword(0x1900 - 8, 0x30000);
    CHECK(p2_rtti_class_name(fake_read, NULL, 0x1900, NULL, name, sizeof(name)) == 0,
          "a type_info outside the image is refused");

    /* A name word outside the image. */
    put_qword(0x1a00 - 8, 0x2200);
    put_qword(0x2200 + 8, 0x30000);
    CHECK(p2_rtti_class_name(fake_read, NULL, 0x1a00, NULL, name, sizeof(name)) == 0,
          "a name pointer outside the image is refused");

    /* A name that is not ASCII: the read stops there, and an empty result is a failure. */
    put_qword(0x1b00 - 8, 0x2300);
    put_qword(0x2300 + 8, 0x2400);
    g_mem[0x2400] = 0x01;
    put_text(0x2401, "junk");
    CHECK(p2_rtti_class_name(fake_read, NULL, 0x1b00, NULL, name, sizeof(name)) == 0,
          "a name that is not printable is refused");

    /* A reader that fails at the name: refused, not a partial name. */
    g_fail_at = 0x2410;
    put_qword(0x1c00 - 8, 0x2500);
    put_qword(0x2500 + 8, 0x2410);
    CHECK(p2_rtti_class_name(fake_read, NULL, 0x1c00, NULL, name, sizeof(name)) == 0,
          "an unreadable name is refused");
    g_fail_at = -1;

    /* The caller's buffer truncates, and the result is still a name. */
    CHECK(p2_rtti_class_name(fake_read, NULL, 0x1000, NULL, name, 6) == 1,
          "a short buffer still yields a name");
    CHECK(strcmp(name, "20Tit") == 0, "the buffer is filled and terminated");
    CHECK(p2_rtti_class_name(fake_read, NULL, 0x1000, NULL, name, 1) == 0,
          "a one-byte buffer cannot hold a name");

    /* The virtual slot target, with the words a real run printed for the level-state holder at
     * `0x40c26fb0` (`out/logs/gq2.log`): slot `+0x0` = 0x407d1ed0, slot `+0x8` = 0x407d1ef0, and
     * the object pointer at `+0x10`. */
    put_qword(0x3000, 0x407d1ed0);
    put_qword(0x3008, 0x407d1ef0);
    put_qword(0x3010, 0x40c26fb0);
    uint64_t fn = 0;
    CHECK(p2_guest_slot_target(fake_read, NULL, 0x3000, 0x8, 0, &fn) == 1,
          "a static table's slot is a code address");
    CHECK(fn == 0x407d1ef0, "the word at +0x8 is the forwarder the run printed");
    CHECK(p2_guest_slot_target(fake_read, NULL, 0x3000, 0x0, 0, &fn) == 1 && fn == 0x407d1ed0,
          "the same table's slot 0 is its other forwarder");
    CHECK(p2_guest_slot_target(fake_read, NULL, 0x3000, 0x10, 0, &fn) == 0,
          "a data pointer is not a code address");
    /* An instance: `[object]` is the vtable, and its slot +0x8 is the target - the shape `SetMode`
     * would use if `[+0x7a0]` held an object instead of the static table. */
    put_qword(0x2000, 0x3100);
    put_qword(0x3100, 0x9999);
    put_qword(0x3108, 0x4034d100);
    CHECK(p2_guest_slot_target(fake_read, NULL, 0x2000, 0x8, 1, &fn) == 1,
          "an instance's vtable slot resolves");
    CHECK(fn == 0x4034d100, "the slot target is the ctor address that was stored there");
    CHECK(p2_guest_slot_target(fake_read, NULL, 0, 0x8, 1, &fn) == 0, "a null object is refused");

    if (g_failures) {
        fprintf(stderr, "classname: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("classname: ok\n");
    return 0;
}

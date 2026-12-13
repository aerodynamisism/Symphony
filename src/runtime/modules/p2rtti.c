/* Class names from a live guest image.
 *
 * A C++ object names its class through its vtable: the word at `[vtable - 8]` is the
 * `type_info` pointer, and the word at `[type_info + 8]` points at the mangled class-name
 * string (Itanium ABI, the layout Peggle 2's libstdc++ uses). Reading those three words is
 * how an object found by address becomes a class name instead of a guess, and the port has
 * done it inline in more than one place (libgnmdriver.c's `[ctlvt]` block, libvideoout.c's
 * `P2_VTNAME`) with different range checks each time.
 *
 * This module is that read, once, with the checks in one place and no dependency on the
 * guest's address space: the caller passes a reader, so a test can supply a small array and
 * the runtime supplies the mapped image. Read-only by construction - there is no writer here.
 */

#include "runtime/modules.h"

#include <string.h>

int p2_rtti_type_info(p2_rtti_read read, void *ctx, uint64_t vtable, uint64_t *type_info)
{
    if (!read || vtable < 8u)
        return 0;
    uint64_t ti = 0;
    if (!read(ctx, vtable - 8u, &ti, sizeof(ti)))
        return 0;
    if (!ti)
        return 0;
    if (type_info)
        *type_info = ti;
    return 1;
}

int p2_rtti_class_name(p2_rtti_read read, void *ctx, uint64_t vtable, uint64_t *type_info,
                       char *out, size_t cap)
{
    if (!out || cap < 2u)
        return 0;
    out[0] = '\0';
    uint64_t ti = 0;
    if (!p2_rtti_type_info(read, ctx, vtable, &ti))
        return 0;
    if (type_info)
        *type_info = ti;
    uint64_t name = 0;
    if (!read(ctx, ti + 8u, &name, sizeof(name)) || !name)
        return 0;
    /* One byte at a time: the name's length is the guest's business, and a reader that is
     * given a length it cannot serve would turn a short string into a failed read. */
    size_t used = 0;
    for (; used + 1u < cap; used++) {
        unsigned char c = 0;
        if (!read(ctx, name + (uint64_t)used, &c, 1u))
            break;
        if (c == 0)
            break;
        /* A mangled class name is ASCII; anything else means this word is not a name. */
        if (c < 0x20u || c > 0x7eu)
            break;
        out[used] = (char)c;
    }
    out[used] = '\0';
    return used ? 1 : 0;
}

/* A virtual slot target, read the way `SetMode` reads it: `[object + slot_off]` is a code
 * address when the object is a static table, and `[[object] + slot_off]` is one when the object is
 * an instance with a vtable. The caller says which with `via_vtable`. Returns 1 and the target when
 * the word is a plausible code address (below the data segment base the image loads at). */
int p2_guest_slot_target(p2_rtti_read read, void *ctx, uint64_t object, uint64_t slot_off,
                         int via_vtable, uint64_t *fn)
{
    if (!read || !object)
        return 0;
    uint64_t base = object;
    if (via_vtable) {
        if (!read(ctx, object, &base, sizeof(base)) || !base)
            return 0;
    }
    uint64_t target = 0;
    if (!read(ctx, base + slot_off, &target, sizeof(target)) || !target)
        return 0;
    /* The image's code segment sits below its data segment; a word at or above the data base is a
     * pointer to an object or to a string, not a function this port can name. */
    if (target >= 0x40c00000ull)
        return 0;
    if (fn)
        *fn = target;
    return 1;
}

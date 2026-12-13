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

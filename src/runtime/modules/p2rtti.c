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

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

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

/* ---- the mapped-segment registry ------------------------------------------------------------
 *
 * The port asked /proc/self/maps the same question in several places (`front_mapped()` in
 * libgnmdriver.c, `p2_hle_guest_pointer()` and `p2_hle_guest_writable()` in modules.c) and each copy
 * parsed the file itself. The guest's address space is exactly the set of readable mappings the
 * process has, so one table answers all of them: every readable segment with its bounds and its
 * permission letter, rebuilt when the caller says the maps may have changed.
 *
 * Measured 2026-12-13 from the loaded image (`readelf -lW analysis/eboot.elf`): the code segment is
 * guest 0x40000000-0x40c02940 (file offset 0x270, filesz 0xc02940) and the read-write segment is
 * guest 0x40c04000-0x412486d8 (file offset 0xc02bb0, filesz 0x4e868, memsz 0x9446d8). The word at
 * `0x40c26fb0+0x10` - the object the level-state holder forwards through - was 0x7f021ad1c870 in one
 * run and 0x7fa548b1c870 in another, inside a library mapping, so it is not an image address at all
 * and no image range may be assumed for it. */
#define P2_SEG_MAX 512

int p2_map_regions(p2_map_region *out, int cap)
{
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps)
        return 0;
    int n = 0;
    char line[512];
    while (fgets(line, sizeof(line), maps)) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {0};
        if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3)
            continue;
        if (perms[0] != 'r' || hi <= lo)
            continue;
        if (out && n < cap) {
            out[n].lo = (uint64_t)lo;
            out[n].hi = (uint64_t)hi;
            out[n].writable = perms[1] == 'w';
        }
        n++;
    }
    fclose(maps);
    return n;
}

#include <stdatomic.h>

/* The readable-span table is cached: `p2_mem_readable()` is called several dozen times per flip by the
 * front-end watches and by RTTI name reads, and parsing `/proc/self/maps` on every call cost ~55 ms per
 * flip (measured 2026-12-15, pass (oy)). A hit consults the cached table. A miss rebuilds the table, at
 * most once every 20 ms so a probe of an unmapped address cannot turn into a maps parse per call; a
 * mapping that appears after the last rebuild is picked up by the next rebuild. */
static p2_map_region g_seg_cache[P2_SEG_MAX];
static int g_seg_cache_n;
static double g_seg_cache_ms;
static atomic_flag g_seg_cache_lock = ATOMIC_FLAG_INIT;

static double p2_seg_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1.0e6;
}

static void p2_seg_lock(void)
{
    while (atomic_flag_test_and_set_explicit(&g_seg_cache_lock, memory_order_acquire))
        ;
}

static void p2_seg_unlock(void)
{
    atomic_flag_clear_explicit(&g_seg_cache_lock, memory_order_release);
}

static int p2_seg_cached(uint64_t addr, uint64_t len)
{
    for (int i = 0; i < g_seg_cache_n && i < P2_SEG_MAX; i++)
        if (addr >= g_seg_cache[i].lo && addr + len <= g_seg_cache[i].hi)
            return 1;
    return 0;
}

int p2_mem_readable(uint64_t addr, uint64_t len)
{
    if (!addr || addr < 0x10000ull || len > UINT64_MAX - addr)
        return 0;
    if (!len)
        len = 1;
    p2_seg_lock();
    if (p2_seg_cached(addr, len)) {
        p2_seg_unlock();
        return 1;
    }
    const double now = p2_seg_now_ms();
    if (g_seg_cache_n > 0 && now - g_seg_cache_ms < 20.0) {
        p2_seg_unlock();
        return 0;
    }
    int n = p2_map_regions(g_seg_cache, P2_SEG_MAX);
    if (n > P2_SEG_MAX)
        n = P2_SEG_MAX;
    g_seg_cache_n = n;
    g_seg_cache_ms = now;
    const int hit = p2_seg_cached(addr, len);
    p2_seg_unlock();
    return hit;
}

int p2_mem_read(uint64_t addr, void *dst, size_t n)
{
    if (!dst || !n)
        return 0;
    if (!p2_mem_readable(addr, (uint64_t)n))
        return 0;
    memcpy(dst, (const void *)(uintptr_t)addr, n);
    return 1;
}
